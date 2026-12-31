#pragma once
#include <abc/brand_config.hpp>

#include <abc/hook_manager.hpp>
#include <abc/ue/traits.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue {

// AHUD-only ingress. It is kept separate from the shared UObject ProcessEvent
// detour because some UE5 games dispatch AHUD frames through AActor::ProcessEvent; the
// generic UObject detour remains the single SDK fan-out point.
class UeActorProcessEventHook final {
public:
    using Callback = std::function<void(
        std::uintptr_t object,
        std::uintptr_t function,
        void* parameters)>;

    explicit UeActorProcessEventHook(
        Callback callback, const UeGenerationTraits& traits = kUe5Traits);
    UeActorProcessEventHook(
        std::unique_ptr<HookBackend> backend, Callback callback,
        const UeGenerationTraits& traits = kUe5Traits);
    UeActorProcessEventHook(
        std::shared_ptr<HookManager> hooks, Callback callback,
        const UeGenerationTraits& traits = kUe5Traits);
    ~UeActorProcessEventHook();

    UeActorProcessEventHook(const UeActorProcessEventHook&) = delete;
    UeActorProcessEventHook& operator=(const UeActorProcessEventHook&) = delete;

    [[nodiscard]] bool Start(void* target);
    bool Stop(
        std::chrono::milliseconds timeout = std::chrono::seconds(5)) noexcept;
    [[nodiscard]] bool Started() const noexcept;
    [[nodiscard]] std::vector<HookRecordView> Snapshot() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ue
ABC_NAMESPACE_END
