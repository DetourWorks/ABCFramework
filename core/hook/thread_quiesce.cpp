#include "abc/thread_quiesce.hpp"
#include <Windows.h>
#include <processsnapshot.h>
#include <cstring>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace {
SRWLOCK g_thread_freeze_lock = SRWLOCK_INIT;
}

ThreadFreezeGuard::ThreadFreezeGuard() noexcept { AcquireSRWLockExclusive(&g_thread_freeze_lock); }
ThreadFreezeGuard::~ThreadFreezeGuard() { ReleaseSRWLockExclusive(&g_thread_freeze_lock); }

namespace {
bool IgnorableThreadError(DWORD error) noexcept {
    return error == ERROR_ACCESS_DENIED || error == ERROR_INVALID_PARAMETER || error == ERROR_NOT_FOUND;
}
bool InImage(DWORD64 ip, std::uintptr_t base, std::size_t size) noexcept {
    return ip >= base && ip - base < size;
}
struct CapturedStack final {
    std::vector<std::uint8_t> storage;
    std::uintptr_t source{}, copy{};
    std::size_t size{};

    bool Contains(std::uintptr_t address, std::size_t length) const noexcept {
        return address >= copy && address - copy <= size && length <= size - (address - copy);
    }
    DWORD64 Rebase(DWORD64 value) const noexcept {
        return value >= source && value - source < size ? copy + (value - source) : value;
    }
    void RebaseContext(CONTEXT& context) const noexcept {
        DWORD64* registers[]{&context.Rax,&context.Rcx,&context.Rdx,&context.Rbx,&context.Rsp,&context.Rbp,
            &context.Rsi,&context.Rdi,&context.R8,&context.R9,&context.R10,&context.R11,
            &context.R12,&context.R13,&context.R14,&context.R15};
        for (auto* value : registers) *value=Rebase(*value);
    }
    void RebaseSavedPointers() noexcept {
        for (std::size_t offset=0;offset+sizeof(DWORD64)<=size;offset+=sizeof(DWORD64)) {
            DWORD64 value{};
            auto* address=reinterpret_cast<void*>(copy+offset);
            std::memcpy(&value,address,sizeof(value));
            value=Rebase(value);
            std::memcpy(address,&value,sizeof(value));
        }
    }
};
bool AtLeafReturn(DWORD64 ip) noexcept {
    std::uint8_t opcode{};
    SIZE_T read{};
    // Without unwind metadata, only RET itself proves that [RSP] is a return
    // address. This includes the continuation of the Windows syscall stubs
    // used by waits, but excludes arbitrary JIT/non-leaf frames.
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(ip),
        &opcode, sizeof(opcode), &read) && read == sizeof(opcode) &&
        (opcode == 0xC3 || opcode == 0xC2);
}

bool AtSystemLeafReturn(DWORD64 ip) noexcept {
    if (!AtLeafReturn(ip)) return false;
    HMODULE module{};
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(ip),&module) && module == GetModuleHandleW(L"ntdll.dll");
}

bool HasInspectableTopFrame(DWORD64 ip, ThreadQuiesceStrategy strategy) noexcept {
    __try {
        DWORD64 image_base{};
        return RtlLookupFunctionEntry(ip,&image_base,nullptr) != nullptr ||
            (strategy == ThreadQuiesceStrategy::PluginImage ? AtLeafReturn(ip) : AtSystemLeafReturn(ip));
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// A thread can be inside end_callback/a wait with a return address in the
// plugin. Follow a bounded reliable chain, never guess a return address from
// an unknown non-leaf frame. Only the local context copy changes.
bool StackTouchesImage(CONTEXT context, std::uintptr_t base, std::size_t size,
                       ThreadQuiesceStrategy strategy, const CapturedStack* stack=nullptr) noexcept {
    __try {
        if (stack) stack->RebaseContext(context);
        const bool shallow = stack && strategy == ThreadQuiesceStrategy::MinHookTrampoline;
        const unsigned depth = shallow ? 2u : 32u;
        const unsigned max_hops = shallow ? 4u : depth;
        unsigned frame{};
        for (unsigned hop = 0; context.Rip; ++hop) {
            if (InImage(context.Rip,base,size)) return true;
            if (frame == depth || hop == max_hops || context.Rsp % sizeof(DWORD64) ||
                (stack && !stack->Contains(context.Rsp,sizeof(DWORD64)))) return false;
            const auto previous_rsp = context.Rsp;
            const auto previous_ip = context.Rip;
            DWORD64 image_base{};
            const auto function = RtlLookupFunctionEntry(context.Rip,&image_base,nullptr);
            if (function) {
                if (stack) {
                    // x64 unwind metadata names a nonvolatile frame register.
                    // It must address our copy before RtlVirtualUnwind reads it.
                    const auto* info=reinterpret_cast<const std::uint8_t*>(image_base+function->UnwindData);
                    const unsigned frame_register=info[3]&15;
                    const DWORD64 registers[]{context.Rax,context.Rcx,context.Rdx,context.Rbx,context.Rsp,context.Rbp,
                        context.Rsi,context.Rdi,context.R8,context.R9,context.R10,context.R11,
                        context.R12,context.R13,context.R14,context.R15};
                    // RET epilogues have already restored the caller's frame
                    // register; their unwind uses RSP rather than that value.
                    if (frame_register && !AtLeafReturn(context.Rip) &&
                        !stack->Contains(registers[frame_register],sizeof(DWORD64)))
                        return strategy != ThreadQuiesceStrategy::PluginImage;
                }
                void* handler{}; DWORD64 establisher{};
                RtlVirtualUnwind(UNW_FLAG_NHANDLER,image_base,context.Rip,function,&context,&handler,&establisher,nullptr);
            } else {
                if (strategy == ThreadQuiesceStrategy::MinHookTrampoline
                        ? !AtSystemLeafReturn(context.Rip) : !AtLeafReturn(context.Rip)) return false;
                SIZE_T read{}; DWORD64 return_address{};
                if (!ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<void*>(context.Rsp),
                        &return_address,sizeof(return_address),&read) || read != sizeof(return_address)) return false;
                context.Rip = return_address; context.Rsp += sizeof(DWORD64);
            }
            // A verified NTDLL RET is a transparent syscall continuation, not
            // one of the two metadata-backed caller frames in the shallow
            // policy. The independent hop bound still limits total work.
            if (!shallow || !AtSystemLeafReturn(previous_ip)) ++frame;
            if (context.Rsp <= previous_rsp) return false;
        }
        return false;
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool InspectThread(HANDLE thread, std::uintptr_t base, std::size_t size,
    ThreadQuiesceStrategy strategy, std::chrono::steady_clock::time_point deadline,
    bool& busy) noexcept {
    try {
        CapturedStack stack;
        constexpr unsigned kMaximumCaptureAttempts = 4;
        for (unsigned attempt = 0; attempt < kMaximumCaptureAttempts; ++attempt) {
            CONTEXT context{};
            DWORD context_error{};
            bool captured{}, in_image{}, fits{}, copied{}, resumed{};
            std::uintptr_t available{};
            {
                ThreadFreezeGuard freeze;
                if (SuspendThread(thread)==DWORD(-1)) {
                    const auto error = GetLastError();
                    DWORD exit_code{};
                    return IgnorableThreadError(error) ||
                        (GetExitCodeThread(thread,&exit_code) && exit_code!=STILL_ACTIVE);
                }
                context.ContextFlags=CONTEXT_FULL;
                MEMORY_BASIC_INFORMATION region{};
                captured=GetThreadContext(thread,&context)!=FALSE;
                context_error = captured ? ERROR_SUCCESS : GetLastError();
                in_image = captured && InImage(context.Rip,base,size);
                const bool queried=captured && VirtualQuery(reinterpret_cast<void*>(context.Rsp),&region,sizeof(region)) &&
                    region.State==MEM_COMMIT && !(region.Protect&(PAGE_GUARD|PAGE_NOACCESS)) && !(context.Rsp%sizeof(DWORD64));
                available=queried ? reinterpret_cast<std::uintptr_t>(region.BaseAddress)+region.RegionSize-context.Rsp : 0;
                fits=available && available<=SIZE_MAX-31 && available+31<=stack.storage.size();
                SIZE_T read{};
                if (fits && !in_image) {
                    stack.source=context.Rsp; stack.size=available;
                    // Preserve the stack's alignment for frame-pointer unwinding.
                    stack.copy=((reinterpret_cast<std::uintptr_t>(stack.storage.data())+15)&~std::uintptr_t{15})+(context.Rsp&15);
                    copied=ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<void*>(stack.source),
                        reinterpret_cast<void*>(stack.copy),available,&read) && read==available;
                }
                // No heap allocation, function-table lookup or host lock occurs
                // while suspended: the thread may own one of those OS/CRT locks.
                resumed=ResumeThread(thread)!=DWORD(-1);
            }
            if (!resumed) return false;
            if (!captured) {
                DWORD exit_code{};
                return IgnorableThreadError(context_error) ||
                    (GetExitCodeThread(thread,&exit_code) && exit_code!=STILL_ACTIVE);
            }
            if (in_image) { busy = true; return true; }
            // An unreadable/guarded/unaligned unrelated stack gives no reliable
            // return frames. Its captured RIP is still authoritative.
            if (!available || available>SIZE_MAX-31) {
                if (strategy == ThreadQuiesceStrategy::FarInlineTrampoline) busy = true;
                return true;
            }
            if (strategy == ThreadQuiesceStrategy::FarInlineTrampoline && fits && copied) {
                // APC/exception dispatch can hide a saved RIP in CONTEXT rather
                // than a normal return frame. Keep the executable owner until
                // all such references have left the stable captured stack.
                for (std::size_t offset = 0; offset + sizeof(DWORD64) <= stack.size; offset += sizeof(DWORD64)) {
                    DWORD64 value{};
                    std::memcpy(&value, reinterpret_cast<const void*>(stack.copy + offset), sizeof(value));
                    if (InImage(value, base, size)) { busy = true; return true; }
                }
            }
            if (strategy != ThreadQuiesceStrategy::FarInlineTrampoline &&
                !HasInspectableTopFrame(context.Rip,strategy)) return true;
            if (fits) {
                if (!copied) {
                    if (strategy == ThreadQuiesceStrategy::FarInlineTrampoline) busy = true;
                    return true;
                }
                // All unwind reads now use a stable stack, even after the real
                // thread returns, reuses its frames or terminates.
                stack.RebaseSavedPointers();
                busy=StackTouchesImage(context,base,size,strategy,&stack) || busy;
                return true;
            }
            // A growing inspectable stack is not evidence of quiescence.
            // Give it a bounded retry budget after resuming the target.
            if (attempt + 1 == kMaximumCaptureAttempts ||
                std::chrono::steady_clock::now() >= deadline) {
                busy = true;
                return true;
            }
            stack.storage.resize(available+31);
        }
        busy = true;
        return true;
    } catch (...) { return false; }
}
}
bool QuiesceExecutableRangeThreads(std::uintptr_t base, std::size_t size,
    std::chrono::steady_clock::time_point deadline, ThreadQuiesceStrategy strategy) noexcept {
    if (!base || !size || size > UINTPTR_MAX - base) return false;
    CONTEXT self{};
    RtlCaptureContext(&self);
    if (StackTouchesImage(self,base,size,strategy)) return false;
    FlushProcessWriteBuffers();
    for (;;) {
        // A system-wide Toolhelp walk can consume the entire stop budget when
        // unloading several plugins. Only this process can own these callbacks.
        const HANDLE process = GetCurrentProcess();
        HPSS snapshot{};
        if (PssCaptureSnapshot(process, PSS_CAPTURE_THREADS, 0, &snapshot) != ERROR_SUCCESS)
            return false;
        HPSSWALK marker{};
        if (PssWalkMarkerCreate(nullptr, &marker) != ERROR_SUCCESS) {
            PssFreeSnapshot(process, snapshot);
            return false;
        }
        PSS_THREAD_ENTRY entry{};
        DWORD result{};
        bool busy{}, failed{};
        while ((result = PssWalkSnapshot(snapshot, PSS_WALK_THREADS, marker,
                                          &entry, sizeof(entry))) == ERROR_SUCCESS) {
            if (entry.ThreadId == GetCurrentThreadId()) continue;
            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                                       FALSE,entry.ThreadId);
            if (!thread) {
                if (!IgnorableThreadError(GetLastError())) failed = true;
                continue;
            }
            if (!InspectThread(thread,base,size,strategy,deadline,busy)) failed=true;
            CloseHandle(thread);
        }
        PssWalkMarkerFree(marker);
        PssFreeSnapshot(process, snapshot);
        if (failed || result != ERROR_NO_MORE_ITEMS) return false;
        if (!busy) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        Sleep(1);
    }
}
ABC_NAMESPACE_END
