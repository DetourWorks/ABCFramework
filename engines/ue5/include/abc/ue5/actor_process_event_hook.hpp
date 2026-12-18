#pragma once
#include <abc/brand_config.hpp>

#include <abc/hook_manager.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue5 {

// AHUD-only ingress. It is kept separate from the shared UObject ProcessEvent
// detour because some UE5 games dispatch AHUD frames through AActor::ProcessEvent; the
// generic UObject detour remains the single SDK fan-out point.
class Ue5ActorProcessEventHook final {
public:
    using Callback = std::function<void(
        std::uintptr_t object,
        std::uintptr_t function,
        void* parameters)>;

    explicit Ue5ActorProcessEventHook(Callback callback);
    Ue5ActorProcessEventHook(
        std::unique_ptr<HookBackend> backend, Callback callback);
    Ue5ActorProcessEventHook(
        std::shared_ptr<HookManager> hooks, Callback callback);
    ~Ue5ActorProcessEventHook();

    Ue5ActorProcessEventHook(const Ue5ActorProcessEventHook&) = delete;
    Ue5ActorProcessEventHook& operator=(const Ue5ActorProcessEventHook&) = delete;

    [[nodiscard]] bool Start(void* target);
    bool Stop(
        std::chrono::milliseconds timeout = std::chrono::seconds(5)) noexcept;
    [[nodiscard]] bool Started() const noexcept;
    [[nodiscard]] std::vector<HookRecordView> Snapshot() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ue5
ABC_NAMESPACE_END
