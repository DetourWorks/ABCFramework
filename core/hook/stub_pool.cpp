#include "abc/stub_pool.hpp"
#include <Windows.h>
#include <cstring>
#include <new>

ABC_NAMESPACE_BEGIN
namespace {
constexpr std::size_t kCodeSize = 0x8000;
constexpr std::size_t kCommittedSize = 0xC000;
}

StubPool::~StubPool() {
    for (void* slab : slabs_) VirtualFree(slab, 0, MEM_RELEASE);
}

StubSlot StubPool::Acquire(void* initial_target) {
    static_assert(std::atomic<void*>::is_always_lock_free);
    static_assert(sizeof(std::atomic<void*>) == 8);
    if (used_ == kSlotsPerSlab) {
        auto* base = static_cast<std::uint8_t*>(VirtualAlloc(
            nullptr, 0x10000, MEM_RESERVE, PAGE_NOACCESS));
        if (!base) throw std::bad_alloc();
        if (!VirtualAlloc(base, kCommittedSize, MEM_COMMIT, PAGE_READWRITE)) {
            VirtualFree(base, 0, MEM_RELEASE);
            throw std::bad_alloc();
        }
        for (std::uint32_t i = 0; i < kSlotsPerSlab; ++i) {
            auto* code = base + i * 16;
            auto* data = base + kCodeSize + i * 8;
            const auto displacement = static_cast<std::int32_t>(data - (code + 6));
            code[0] = 0xFF; code[1] = 0x25;
            std::memcpy(code + 2, &displacement, sizeof(displacement));
            std::memset(code + 6, 0xCC, 10);
            new (data) std::atomic<void*>(nullptr);
        }
        DWORD previous{};
        if (!VirtualProtect(base, kCodeSize, PAGE_EXECUTE_READ, &previous) ||
            !FlushInstructionCache(GetCurrentProcess(), base, kCodeSize)) {
            VirtualFree(base, 0, MEM_RELEASE);
            throw std::bad_alloc();
        }
        try { slabs_.push_back(base); }
        catch (...) { VirtualFree(base, 0, MEM_RELEASE); throw; }
        used_ = 0;
    }
    auto* base = static_cast<std::uint8_t*>(slabs_.back());
    StubSlot result{base + used_ * 16,
        reinterpret_cast<std::atomic<void*>*>(base + kCodeSize + used_ * 8),
        static_cast<std::uint32_t>(slabs_.size() - 1), used_++};
    result.target_slot->store(initial_target, std::memory_order_release);
    return result;
}

void StubPool::Retire(StubSlot slot, void* fallback) noexcept {
    if (slot.target_slot) slot.target_slot->store(fallback, std::memory_order_release);
    // Keep published addresses unique for the manager lifetime. Reusing a slot
    // after a time-based grace period cannot prove that cached Original is gone.
}

bool StubPool::OwnsCodeAddress(const void* address) const noexcept {
    const auto value = reinterpret_cast<std::uintptr_t>(address);
    for (const void* slab : slabs_) {
        const auto base = reinterpret_cast<std::uintptr_t>(slab);
        if (value >= base && value - base < kCodeSize) return true;
    }
    return false;
}
ABC_NAMESPACE_END
