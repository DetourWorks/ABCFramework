#include "abc/hook_manager.hpp"
#include "abc/thread_quiesce.hpp"

#include <MinHook.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>

ABC_NAMESPACE_BEGIN
namespace {

constexpr std::size_t kTrampolineBlockSize = 0x1000;
constexpr std::uintptr_t kAllocationGranularity = 0x10000;
constexpr std::size_t kPlaceholderSlots = 48;

// MinHook keeps a single process-wide trampoline block list (g_pMemoryBlocks),
// while products may construct multiple HookManager/MinHookBackend instances
// (renderer, player motion, dispatch tick, plugin hooks). Block tracking and
// RWX<->RX transitions must therefore be process-global and synchronized under
// one lock, using plain zero-initialized POD globals (TLS-free for manual map).
struct TrackedBlock final {
    void* base{};
    std::size_t ref_count{};
};

struct TargetBlockEntry final {
    void* target{};
    void* block_base{};
    void* trampoline{};
};

SRWLOCK g_minhook_lock = SRWLOCK_INIT;
std::atomic<std::size_t> g_init_refcount{0};
bool g_owns_minhook_init = false;

TrackedBlock* g_blocks = nullptr;
std::size_t g_block_count = 0;
std::size_t g_block_capacity = 0;

TargetBlockEntry* g_targets = nullptr;
std::size_t g_target_count = 0;
std::size_t g_target_capacity = 0;

std::atomic<std::uint64_t> g_placement_entropy{0};

std::uint64_t NextEntropy() noexcept {
    std::uint64_t current = g_placement_entropy.load(std::memory_order_relaxed);
    for (;;) {
        std::uint64_t base = current;
        if (base == 0) {
            LARGE_INTEGER counter{};
            QueryPerformanceCounter(&counter);
            base =
                static_cast<std::uint64_t>(counter.QuadPart) ^
                (static_cast<std::uint64_t>(GetTickCount64()) << 17) ^
                (static_cast<std::uint64_t>(GetCurrentThreadId()) << 41) ^
                reinterpret_cast<std::uintptr_t>(&counter);
            if (base == 0) base = 0x9e3779b97f4a7c15ULL;
        }
        const std::uint64_t next =
            base * 6364136223846793005ULL + 1442695040888963407ULL;
        if (g_placement_entropy.compare_exchange_weak(
                current, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return next + (next >> 31);
        }
    }
}

struct PlaceholderBuffer final {
    std::array<void*, kPlaceholderSlots> blocks{};
    std::size_t count{};

    ~PlaceholderBuffer() { Release(); }

    void Reserve(void* target) noexcept {
        if (target == nullptr) return;
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(target, &info, sizeof(info)) == 0) return;
        const auto slot = reinterpret_cast<std::uintptr_t>(info.AllocationBase);
        const std::size_t requested =
            1 + static_cast<std::size_t>(NextEntropy() % kPlaceholderSlots);
        for (std::size_t index = 1; index <= requested && count < blocks.size(); ++index) {
            if (slot < kAllocationGranularity * (index + 1)) break;
            const auto address = slot - kAllocationGranularity * index;
            MEMORY_BASIC_INFORMATION candidate{};
            if (!VirtualQuery(reinterpret_cast<void*>(address), &candidate, sizeof(candidate)) ||
                candidate.State != MEM_FREE ||
                address < reinterpret_cast<std::uintptr_t>(candidate.BaseAddress) ||
                candidate.RegionSize - (address - reinterpret_cast<std::uintptr_t>(candidate.BaseAddress)) <
                    kAllocationGranularity) continue;
            if (void* block = VirtualAlloc(
                    reinterpret_cast<void*>(address), kTrampolineBlockSize,
                    MEM_RESERVE, PAGE_NOACCESS);
                block != nullptr) {
                blocks[count++] = block;
            }
        }
    }

    void Release() noexcept {
        for (std::size_t index = 0; index < count; ++index) {
            if (blocks[index] != nullptr) {
                static_cast<void>(VirtualFree(blocks[index], 0, MEM_RELEASE));
                blocks[index] = nullptr;
            }
        }
        count = 0;
    }
};

template <typename T>
bool EnsureCapacityLocked(T*& buffer, std::size_t& capacity, std::size_t required) noexcept {
    if (required <= capacity) return true;
    const std::size_t next_capacity = capacity == 0 ? 16U : capacity * 2U;
    const std::size_t grown_capacity = next_capacity < required ? required : next_capacity;
    if (grown_capacity > (std::numeric_limits<std::size_t>::max)() / sizeof(T)) return false;
    HANDLE heap = GetProcessHeap();
    if (heap == nullptr) return false;
    void* grown = buffer == nullptr
        ? HeapAlloc(heap, 0, grown_capacity * sizeof(T))
        : HeapReAlloc(heap, 0, buffer, grown_capacity * sizeof(T));
    if (grown == nullptr) return false;
    buffer = static_cast<T*>(grown);
    capacity = grown_capacity;
    return true;
}

void SoftenAllBlocksLocked() noexcept {
    for (std::size_t index = 0; index < g_block_count; ++index) {
        DWORD previous{};
        static_cast<void>(VirtualProtect(
            g_blocks[index].base, kTrampolineBlockSize, PAGE_EXECUTE_READWRITE, &previous));
    }
}

void HardenAllBlocksLocked() noexcept {
    HANDLE process = GetCurrentProcess();
    for (std::size_t index = 0; index < g_block_count; ++index) {
        DWORD previous{};
        static_cast<void>(VirtualProtect(
            g_blocks[index].base, kTrampolineBlockSize, PAGE_EXECUTE_READ, &previous));
        static_cast<void>(FlushInstructionCache(
            process, g_blocks[index].base, kTrampolineBlockSize));
    }
}

void TrackGlobalHookLocked(void* target, void* trampoline) noexcept {
    if (target == nullptr || trampoline == nullptr) return;
    for (std::size_t index = 0; index < g_target_count; ++index) {
        if (g_targets[index].target == target) return;
    }
    const auto base = reinterpret_cast<void*>(
        reinterpret_cast<std::uintptr_t>(trampoline) &
        ~(static_cast<std::uintptr_t>(kTrampolineBlockSize) - 1));
    if (!EnsureCapacityLocked(g_targets, g_target_capacity, g_target_count + 1)) return;
    std::size_t block_index = g_block_count;
    for (std::size_t index = 0; index < g_block_count; ++index) {
        if (g_blocks[index].base == base) {
            block_index = index;
            break;
        }
    }
    if (block_index == g_block_count) {
        if (!EnsureCapacityLocked(g_blocks, g_block_capacity, g_block_count + 1)) return;
        g_blocks[g_block_count++] = TrackedBlock{base, 1};
    } else {
        ++g_blocks[block_index].ref_count;
    }
    g_targets[g_target_count++] = TargetBlockEntry{target, base, trampoline};
}

void UntrackGlobalHookLocked(void* target) noexcept {
    if (target == nullptr) return;
    void* base = nullptr;
    for (std::size_t index = 0; index < g_target_count; ++index) {
        if (g_targets[index].target == target) {
            base = g_targets[index].block_base;
            g_targets[index] = g_targets[--g_target_count];
            break;
        }
    }
    if (base == nullptr) return;
    for (std::size_t index = 0; index < g_block_count; ++index) {
        if (g_blocks[index].base != base) continue;
        if (g_blocks[index].ref_count > 1) {
            --g_blocks[index].ref_count;
        } else {
            // MinHook releases a trampoline block via VirtualFree when its last
            // slot is removed; drop it before re-applying protection.
            g_blocks[index] = g_blocks[--g_block_count];
        }
        return;
    }
}

class MinHookBackend final : public HookBackend {
public:
    static bool Result(MH_STATUS status, void* target, HookBackendError* error) noexcept {
        if (status == MH_OK) return true;
        if (!error) return false;
        error->ip = reinterpret_cast<std::uintptr_t>(target);
        switch (status) {
        case MH_ERROR_ALREADY_CREATED: error->code = HookBackendError::Code::AlreadyExists; break;
        case MH_ERROR_NOT_EXECUTABLE: error->code = HookBackendError::Code::NotExecutable; break;
        case MH_ERROR_UNSUPPORTED_FUNCTION: error->code = HookBackendError::Code::RelocationFailed; break;
        case MH_ERROR_MEMORY_ALLOC: error->code = HookBackendError::Code::NotEnoughSpace; break;
        case MH_ERROR_MEMORY_PROTECT: error->code = HookBackendError::Code::ProtectFailed; break;
        default: error->code = HookBackendError::Code::Unknown; break;
        }
        try { error->detail = MH_StatusToString(status); } catch (...) {}
        return false;
    }
    bool Initialize() noexcept override {
        AcquireSRWLockExclusive(&g_minhook_lock);
        if (initialized_) {
            ReleaseSRWLockExclusive(&g_minhook_lock);
            return true;
        }
        if (g_init_refcount.load(std::memory_order_relaxed) == 0) {
            const MH_STATUS status = MH_Initialize();
            if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
                ReleaseSRWLockExclusive(&g_minhook_lock);
                return false;
            }
            g_owns_minhook_init = (status == MH_OK);
        }
        g_init_refcount.fetch_add(1, std::memory_order_release);
        initialized_ = true;
        ReleaseSRWLockExclusive(&g_minhook_lock);
        return true;
    }

    void Uninitialize() noexcept override {
        AcquireSRWLockExclusive(&g_minhook_lock);
        if (!initialized_) {
            ReleaseSRWLockExclusive(&g_minhook_lock);
            return;
        }
        initialized_ = false;
        const auto remaining = g_init_refcount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining == 0) {
            SoftenAllBlocksLocked();
            if (g_owns_minhook_init) {
                {
                    ThreadFreezeGuard freeze;
                    static_cast<void>(MH_Uninitialize());
                }
                g_block_count = 0;
                g_target_count = 0;
            } else HardenAllBlocksLocked();
            g_owns_minhook_init = false;
        }
        ReleaseSRWLockExclusive(&g_minhook_lock);
    }

    bool Create(void* target, void* detour, void** original, HookBackendError* error) noexcept override {
        if (target == nullptr || detour == nullptr || original == nullptr) {
            if (error) error->code = HookBackendError::Code::InvalidArgument;
            return false;
        }
        AcquireSRWLockExclusive(&g_minhook_lock);
        if (!initialized_) {
            ReleaseSRWLockExclusive(&g_minhook_lock);
            return false;
        }
        // A successful physical hook must always have an RX/provenance record,
        // including the trampoline range needed by deferred reclamation.
        if (!EnsureCapacityLocked(g_targets,g_target_capacity,g_target_count+1) ||
            !EnsureCapacityLocked(g_blocks,g_block_capacity,g_block_count+1)) {
            if (error) error->code=HookBackendError::Code::BadAllocation;
            ReleaseSRWLockExclusive(&g_minhook_lock);
            return false;
        }
        SoftenAllBlocksLocked();
        PlaceholderBuffer placeholders;
        placeholders.Reserve(target);
        MH_STATUS status = MH_CreateHook(target, detour, original);
        placeholders.Release();
        // Placement diversity must never consume the last usable near slot.
        // An unsuccessful allocation creates no MinHook entry, so retry the
        // same operation after releasing every optional reservation.
        if (status == MH_ERROR_MEMORY_ALLOC) {
            status = MH_CreateHook(target, detour, original);
        }
        if (status != MH_OK) {
            HardenAllBlocksLocked();
            ReleaseSRWLockExclusive(&g_minhook_lock);
            return Result(status, target, error);
        }
        TrackGlobalHookLocked(target, *original);
        HardenAllBlocksLocked();
        ReleaseSRWLockExclusive(&g_minhook_lock);
        return true;
    }

    bool Enable(void* target, HookBackendError* error) noexcept override {
        AcquireSRWLockExclusive(&g_minhook_lock);
        const auto status = [&] {
            ThreadFreezeGuard freeze;
            return MH_EnableHook(target);
        }();
        ReleaseSRWLockExclusive(&g_minhook_lock);
        return status == MH_ERROR_ENABLED || Result(status, target, error);
    }

    bool Disable(void* target, HookBackendError* error) noexcept override {
        AcquireSRWLockExclusive(&g_minhook_lock);
        const auto status = [&] {
            ThreadFreezeGuard freeze;
            return MH_DisableHook(target);
        }();
        ReleaseSRWLockExclusive(&g_minhook_lock);
        return status == MH_ERROR_DISABLED || Result(status, target, error);
    }

    bool Remove(void* target, HookBackendError* error, std::chrono::steady_clock::time_point deadline) noexcept override {
        void* trampoline{};
        AcquireSRWLockShared(&g_minhook_lock);
        for (std::size_t index=0;index<g_target_count;++index)
            if (g_targets[index].target==target) { trampoline=g_targets[index].trampoline; break; }
        ReleaseSRWLockShared(&g_minhook_lock);
        // MinHook x64 allocates 64-byte MEMORY_SLOTs. Disable alone does not
        // cover a failed-lease detour that was already forwarding through one.
        if (trampoline && !QuiesceExecutableRangeThreads(reinterpret_cast<std::uintptr_t>(trampoline),64,deadline,
                ThreadQuiesceStrategy::MinHookTrampoline)) {
            if (error) {
                error->code=HookBackendError::Code::DrainTimedOut;
                error->ip=reinterpret_cast<std::uintptr_t>(target);
                try { error->detail="trampoline execution did not quiesce before removal"; } catch (...) {}
            }
            return false;
        }
        AcquireSRWLockExclusive(&g_minhook_lock);
        SoftenAllBlocksLocked();
        const auto status = [&] {
            ThreadFreezeGuard freeze;
            return MH_RemoveHook(target);
        }();
        const bool removed = status == MH_OK;
        if (removed) UntrackGlobalHookLocked(target);
        HardenAllBlocksLocked();
        ReleaseSRWLockExclusive(&g_minhook_lock);
        return removed || Result(status, target, error);
    }

    bool QueueEnable(void* target) noexcept override {
        AcquireSRWLockExclusive(&g_minhook_lock);
        const MH_STATUS status = MH_QueueEnableHook(target);
        ReleaseSRWLockExclusive(&g_minhook_lock);
        return status == MH_OK || status == MH_ERROR_ENABLED;
    }

    bool QueueDisable(void* target) noexcept override {
        AcquireSRWLockExclusive(&g_minhook_lock);
        const MH_STATUS status = MH_QueueDisableHook(target);
        ReleaseSRWLockExclusive(&g_minhook_lock);
        return status == MH_OK || status == MH_ERROR_DISABLED;
    }

    bool ApplyQueued() noexcept override {
        AcquireSRWLockExclusive(&g_minhook_lock);
        const auto status = [&] {
            ThreadFreezeGuard freeze;
            return MH_ApplyQueued();
        }();
        ReleaseSRWLockExclusive(&g_minhook_lock);
        return status == MH_OK;
    }

private:
    bool initialized_{};
};

}  // namespace

std::unique_ptr<HookBackend> CreateMinHookBackend() {
    return std::make_unique<MinHookBackend>();
}

ABC_NAMESPACE_END
