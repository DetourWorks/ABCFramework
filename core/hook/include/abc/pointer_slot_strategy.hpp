#pragma once
#include <abc/brand_config.hpp>
#include "abc/hook_manager.hpp"
#include <memory>

ABC_NAMESPACE_BEGIN
// Access is serialized by the owning HookManager.
class ShadowVTableRegistry final {
public:
    ShadowVTableRegistry();
    ~ShadowVTableRegistry();
    std::unique_ptr<PhysicalHookStrategy> Create(TargetKey key, std::uint32_t count);
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
std::unique_ptr<PhysicalHookStrategy> CreatePointerSlotStrategy(std::uintptr_t slot);
bool ExchangeHookPointer(void** slot, void* expected, void* desired,
                         HookBackendError* error, std::uint32_t* pending_protection) noexcept;
ABC_NAMESPACE_END
