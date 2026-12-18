#pragma once

#include "abc/hook_manager.hpp"
#include "abc/target_resolver.hpp"
#include "abc/thread_quiesce.hpp"
#include <Windows.h>
#include <TlHelp32.h>
#include <hde64.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace detail {

// The fallback never relocates calls or branches: no suspended or deeply nested
// caller can retain a return address into its trampoline. Unsupported entries
// remain an explicit relocation failure instead of guessing instruction meaning.
class FarInlineHook final {
    static constexpr std::size_t kJumpSize = 14;
    static constexpr std::size_t kContinuationSize = kJumpSize + 1;
    static constexpr std::size_t kMaximumPrefix = 32;
    struct ThreadState { DWORD id{}; HANDLE handle{}; bool suspended{}; };
    class FrozenThreads final {
    public:
        ~FrozenThreads() {
            for (auto& thread : threads_) if (thread.suspended) ResumeThread(thread.handle);
            for (auto& thread : threads_) CloseHandle(thread.handle);
        }
        bool Acquire(std::uintptr_t begin, std::size_t size) noexcept {
            // Open/store all handles before suspension; vector growth must not
            // wait for a heap lock held by a thread we have already suspended.
            try {
                // Reserve before freezing: snapshot enumeration and newly opened
                // handles never grow the vector while another thread owns the heap.
                threads_.reserve(1024);
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
                for (;;) {
                    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                    if (snapshot == INVALID_HANDLE_VALUE) return false;
                    THREADENTRY32 entry{sizeof(entry)};
                    if (!Thread32First(snapshot, &entry)) { CloseHandle(snapshot); return false; }
                    bool added{};
                    do {
                        if (entry.th32OwnerProcessID != GetCurrentProcessId() ||
                            entry.th32ThreadID == GetCurrentThreadId()) continue;
                        const auto existing = std::find_if(threads_.begin(), threads_.end(), [&](const ThreadState& thread) {
                            DWORD exit{};
                            return thread.id == entry.th32ThreadID &&
                                (!GetExitCodeThread(thread.handle, &exit) || exit == STILL_ACTIVE);
                        });
                        if (existing != threads_.end()) continue;
                        if (threads_.size() == threads_.capacity()) { CloseHandle(snapshot); return false; }
                        HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                            THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
                        if (!handle) {
                            if (GetLastError() == ERROR_INVALID_PARAMETER) continue;
                            CloseHandle(snapshot); return false;
                        }
                        threads_.push_back({entry.th32ThreadID, handle, false});
                        added = true;
                    } while (Thread32Next(snapshot, &entry));
                    const DWORD enumeration_error = GetLastError();
                    CloseHandle(snapshot);
                    if (enumeration_error != ERROR_NO_MORE_FILES) return false;
                    if (!added) return true; // Fixed point: no new live thread IDs.
                    for (auto& thread : threads_) {
                        if (thread.suspended) continue;
                        if (SuspendThread(thread.handle) == DWORD(-1)) {
                            DWORD exit{};
                            if (GetExitCodeThread(thread.handle, &exit) && exit != STILL_ACTIVE) continue;
                            return false;
                        }
                        thread.suspended = true;
                        CONTEXT context{}; context.ContextFlags = CONTEXT_CONTROL;
                        if (!GetThreadContext(thread.handle, &context)) {
                            DWORD exit{};
                            if (GetExitCodeThread(thread.handle, &exit) && exit != STILL_ACTIVE) continue;
                            return false;
                        }
                        if (context.Rip >= begin && context.Rip - begin < size) return false;
                    }
                    if (std::chrono::steady_clock::now() >= deadline) return false;
                }
            } catch (...) { return false; }
        }
    private:
        std::vector<ThreadState> threads_;
    };

public:
    ~FarInlineHook() {
        // Failed reclamation deliberately retains executable storage and pdata.
        // HookManager keeps the strategy for retry whenever ingress was published.
        if (!published_) Free();
    }
    bool Attach(std::uintptr_t target, void* stub, std::uintptr_t* original,
                std::atomic<void*>& entry, HookBackendError* error) noexcept {
        target_ = target;
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<void*>(target), &region, sizeof(region)) ||
            region.State != MEM_COMMIT ||
            reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize - target < kMaximumPrefix)
            return Fail(error, HookBackendError::Code::DecodeFailed, "far snapshot crosses a memory protection boundary");
        if (!ReadHookMemory(target, saved_.data(), kMaximumPrefix))
            return Fail(error, HookBackendError::Code::DecodeFailed, "far entry snapshot failed");
        DWORD64 image{};
        const auto* function = RtlLookupFunctionEntry(target, &image, nullptr);
        std::array<std::uint8_t, 260> unwind{};
        std::size_t unwind_size{};
        std::size_t required = kJumpSize;
        if (function) {
            if (image + function->BeginAddress != target ||
                !ReadHookMemory(image + function->UnwindData, unwind.data(), 4) ||
                unwind[0] != 1)
                return Fail(error, HookBackendError::Code::RelocationFailed,
                    "far entry requires an unchained version-1 unwind at its function boundary");
            unwind_size = 4 + ((static_cast<std::size_t>(unwind[2]) + 1) & ~std::size_t{1}) * 2;
            if (unwind_size > unwind.size() || !ReadHookMemory(image + function->UnwindData,
                    unwind.data(), unwind_size))
                return Fail(error, HookBackendError::Code::RelocationFailed, "far unwind is unreadable");
            required = (std::max)(required, static_cast<std::size_t>(unwind[1]));
            if (required > kMaximumPrefix || image + function->EndAddress < target + required)
                return Fail(error, HookBackendError::Code::RelocationFailed, "far prologue exceeds snapshot");
        }
        while (prefix_ < required) {
            hde64s instruction{};
            const auto length = hde64_disasm(saved_.data() + prefix_, &instruction);
            if (!length || instruction.flags & F_ERROR || prefix_ + length > kMaximumPrefix ||
                instruction.flags & F_RELATIVE || instruction.opcode == 0xE8 ||
                instruction.opcode == 0xC4 || instruction.opcode == 0xC5 || instruction.opcode == 0x62 ||
                (instruction.opcode == 0x0F && (instruction.opcode2 == 0x38 || instruction.opcode2 == 0x3A)) ||
                instruction.opcode == 0xC2 || instruction.opcode == 0xC3 ||
                instruction.opcode == 0xCA || instruction.opcode == 0xCB ||
                instruction.opcode == 0xCF || instruction.opcode == 0xCC ||
                instruction.opcode == 0xCD || instruction.opcode == 0xF1 ||
                instruction.opcode == 0xF4 || instruction.opcode == 0xEA || instruction.opcode == 0x9A ||
                (instruction.opcode == 0xC7 && instruction.modrm == 0xF8) ||
                (instruction.opcode == 0x0F && (instruction.opcode2 == 0x05 || instruction.opcode2 == 0x07 ||
                    instruction.opcode2 == 0x34 || instruction.opcode2 == 0x35 || instruction.opcode2 == 0x0B)) ||
                (instruction.opcode == 0xFF && instruction.modrm_reg >= 2 && instruction.modrm_reg <= 5))
                return Fail(error, HookBackendError::Code::RelocationFailed,
                    "far entry contains unsupported control flow");
            if ((instruction.flags & F_MODRM) && instruction.modrm_mod == 0 &&
                instruction.modrm_rm == 5 && instruction.p_67)
                return Fail(error, HookBackendError::Code::RelocationFailed,
                    "far entry contains unsupported address-size-relative operand");
            // No unwind metadata means an ABI leaf. Only allow instructions
            // proven not to change RSP or nonvolatile registers in that case.
            if (!function && !LeafInstruction(instruction))
                return Fail(error, HookBackendError::Code::RelocationFailed,
                    "far entry has no unwind metadata for its prologue");
            prefix_ += length;
        }
        if (function && image + function->EndAddress < target + prefix_)
            return Fail(error, HookBackendError::Code::RelocationFailed, "far prefix crosses function end");
        memory_ = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096,
            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!memory_) return Fail(error, HookBackendError::Code::BadAllocation, "far trampoline allocation failed");
        std::memcpy(memory_, saved_.data(), prefix_);
        std::size_t offset{};
        while (offset < prefix_) {
            hde64s instruction{};
            const auto length = hde64_disasm(saved_.data() + offset, &instruction);
            if ((instruction.flags & F_MODRM) && instruction.modrm_mod == 0 &&
                instruction.modrm_rm == 5 && !instruction.p_67) {
                const auto destination = static_cast<std::int64_t>(target + offset + length) +
                    static_cast<std::int32_t>(instruction.disp.disp32);
                const auto displacement = destination -
                    static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(memory_) + offset + length);
                if (displacement < (std::numeric_limits<std::int32_t>::min)() ||
                    displacement > (std::numeric_limits<std::int32_t>::max)())
                    return Fail(error, HookBackendError::Code::RelocationFailed,
                        "far RIP-relative operand is outside signed displacement range");
                const auto immediate = (instruction.flags & F_IMM8 ? 1U : 0U) +
                    (instruction.flags & F_IMM16 ? 2U : 0U) + (instruction.flags & F_IMM32 ? 4U : 0U) +
                    (instruction.flags & F_IMM64 ? 8U : 0U);
                const auto relocated = static_cast<std::int32_t>(displacement);
                std::memcpy(memory_ + offset + length - immediate - 4, &relocated, sizeof(relocated));
            }
            offset += length;
        }
        // A bare FF 25 is recognized as a tail-call epilogue by the Windows
        // unwinder, although this trampoline still owns the original frame.
        // The CS override is ignored by x64 execution and makes this a body
        // instruction, so RtlVirtualUnwind applies the cloned unwind codes.
        memory_[prefix_] = 0x2E;
        Jump(memory_ + prefix_ + 1, target + prefix_);
        if (function) {
            std::memcpy(memory_ + 128, unwind.data(), unwind_size);
            auto* runtime = reinterpret_cast<RUNTIME_FUNCTION*>(memory_ + 512);
            *runtime = {0, static_cast<DWORD>(prefix_ + kContinuationSize), 128};
            runtime_ = runtime;
        }
        DWORD previous{};
        if (!VirtualProtect(memory_, 4096, PAGE_EXECUTE_READ, &previous) ||
            !FlushInstructionCache(GetCurrentProcess(), memory_, 4096))
            return Fail(error, HookBackendError::Code::ProtectFailed, "far trampoline protection failed");
        if (runtime_ && !RtlAddFunctionTable(runtime_, 1, reinterpret_cast<DWORD64>(memory_)))
            return Fail(error, HookBackendError::Code::RelocationFailed, "far unwind registration failed");
        registered_ = runtime_ != nullptr;
        Jump(patch_.data(), reinterpret_cast<std::uintptr_t>(stub));
        *original = reinterpret_cast<std::uintptr_t>(memory_);
        entry.store(memory_, std::memory_order_release);
        if (!Patch(saved_.data(), patch_.data(), prefix_))
            return Fail(error, HookBackendError::Code::OwnershipLost, "far entry changed or patch threads could not quiesce");
        published_ = true;
        return true;
    }
    bool Detach(HookBackendError* error) noexcept {
        if (!published_ || detached_) return true;
        if (!Patch(patch_.data(), saved_.data(), kJumpSize))
            return Fail(error, HookBackendError::Code::OwnershipLost, "far entry restore is busy or no longer owned");
        detached_ = true;
        return true;
    }
    bool Reclaim(std::chrono::steady_clock::time_point deadline, HookBackendError* error) noexcept {
        if (!memory_) return true;
        if (!published_) return Free();
        if (published_ && !detached_) return false;
        do {
            if (!QuiesceExecutableRangeThreads(reinterpret_cast<std::uintptr_t>(memory_),
                    prefix_ + kContinuationSize, deadline, ThreadQuiesceStrategy::FarInlineTrampoline))
                return Fail(error, HookBackendError::Code::DrainTimedOut,
                    "far trampoline return contexts did not quiesce");
            bool safe{};
            {
                ThreadFreezeGuard freeze;
                FrozenThreads frozen;
                safe = frozen.Acquire(reinterpret_cast<std::uintptr_t>(memory_), prefix_ + kContinuationSize);
            }
            // Ingress has already been retired. With no calls/branches in the
            // prefix, resumed threads cannot acquire a new trampoline return.
            // Unregister outside suspension: the OS unwind table lock might
            // have been held by one of those threads.
            if (safe) return Free();
            if (std::chrono::steady_clock::now() >= deadline) break;
            Sleep(1);
        } while (true);
        return Fail(error, HookBackendError::Code::DrainTimedOut, "far trampoline execution did not quiesce");
    }
private:
    static bool LeafInstruction(const hde64s& instruction) noexcept {
        const auto volatile_register = [](unsigned reg) { return reg < 3 || (reg >= 8 && reg <= 11); };
        if (instruction.opcode == 0x90 ||
            (instruction.opcode == 0x0F && instruction.opcode2 == 0x1F)) return true;
        if (instruction.opcode >= 0xB8 && instruction.opcode <= 0xBF)
            return volatile_register((instruction.opcode - 0xB8) + instruction.rex_b * 8);
        if (instruction.opcode == 0x8B || instruction.opcode == 0x8D)
            return volatile_register(instruction.modrm_reg + instruction.rex_r * 8);
        if (instruction.opcode == 0x89)
            return instruction.modrm_mod != 3 || volatile_register(instruction.modrm_rm + instruction.rex_b * 8);
        return false;
    }
    static void Jump(std::uint8_t* out, std::uintptr_t destination) noexcept {
        out[0] = 0xFF; out[1] = 0x25; std::memset(out + 2, 0, 4);
        std::memcpy(out + 6, &destination, sizeof(destination));
    }
    bool Patch(const std::uint8_t* expected, const std::uint8_t* replacement,
               std::size_t busy_range) noexcept {
        ThreadFreezeGuard freeze;
        FrozenThreads frozen;
        std::array<std::uint8_t, kJumpSize> current{};
        if (!frozen.Acquire(target_, busy_range) ||
            !ReadHookMemory(target_, current.data(), current.size()) ||
            std::memcmp(current.data(), expected, current.size()) != 0) return false;
        DWORD previous{};
        if (!VirtualProtect(reinterpret_cast<void*>(target_), kJumpSize, PAGE_EXECUTE_READWRITE, &previous)) return false;
        std::memcpy(reinterpret_cast<void*>(target_), replacement, kJumpSize);
        DWORD ignored{};
        const bool protected_again = VirtualProtect(reinterpret_cast<void*>(target_), kJumpSize, previous, &ignored) != FALSE;
        const bool flushed = FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(target_), kJumpSize) != FALSE;
        // The entry has changed even if restoring page protection fails. Keep
        // its executable owner alive rather than freeing a published target.
        if (!protected_again || !flushed) published_ = true;
        return true;
    }
    bool Fail(HookBackendError* error, HookBackendError::Code code, const char* message) noexcept {
        if (error) {
            error->code = code; error->ip = target_;
            try { error->detail = message; } catch (...) {}
        }
        return false;
    }
    bool Free() noexcept {
        if (registered_ && !RtlDeleteFunctionTable(runtime_)) return false;
        if (memory_) VirtualFree(memory_, 0, MEM_RELEASE);
        memory_ = nullptr; runtime_ = nullptr; registered_ = false;
        return true;
    }
    std::uintptr_t target_{};
    // HDE can examine a complete 15-byte instruction at the final snapshot
    // offset. Padding is never emitted; a crossing instruction is rejected.
    std::array<std::uint8_t, kMaximumPrefix + 15> saved_{};
    std::array<std::uint8_t, kJumpSize> patch_{};
    std::uint8_t* memory_{};
    PRUNTIME_FUNCTION runtime_{};
    std::size_t prefix_{};
    bool registered_{}, published_{}, detached_{};
};
} // namespace detail
ABC_NAMESPACE_END
