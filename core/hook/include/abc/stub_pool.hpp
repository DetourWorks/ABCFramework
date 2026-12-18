#pragma once
#include <abc/brand_config.hpp>

#include <atomic>
#include <cstdint>
#include <vector>

ABC_NAMESPACE_BEGIN

struct StubSlot final {
    void* code_address{};
    std::atomic<void*>* target_slot{};
    std::uint32_t slab_index{};
    std::uint32_t slot_index{};
};

// Serialized by HookManager. Published code is immutable until pool destruction.
class StubPool final {
public:
    static constexpr std::uint32_t kSlotsPerSlab = 2048;
    ~StubPool();
    StubSlot Acquire(void* initial_target);
    void Retire(StubSlot slot, void* safe_fallback_target) noexcept;
    bool OwnsCodeAddress(const void* address) const noexcept;
private:
    std::vector<void*> slabs_;
    std::uint32_t used_{kSlotsPerSlab};
};

ABC_NAMESPACE_END
