#pragma once
#include <abc/brand_config.hpp>

#include <abc/hook_manager.hpp>
#include <abc/ue/process_event.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue {

class UeProcessEventHook final {
public:
    // The original invoker is valid only for the synchronous callback. It
    // bypasses this detour so callback-owned UE calls cannot recursively enter
    // the Actor event ingress.
    using Callback = std::function<void(
        std::uintptr_t object,
        std::uintptr_t function,
        void* parameters,
        const UeProcessEventInvoker& original)>;
    using PreCallback = std::function<void(
        std::uintptr_t object, std::uintptr_t function, void* parameters)>;

    explicit UeProcessEventHook(
        Callback callback, PreCallback pre_callback = {},
        const UeGenerationTraits& traits = kUe5Traits);
    UeProcessEventHook(
        std::unique_ptr<HookBackend> backend, Callback callback,
        PreCallback pre_callback = {},
        const UeGenerationTraits& traits = kUe5Traits);
    UeProcessEventHook(
        std::shared_ptr<HookManager> hooks, Callback callback,
        PreCallback pre_callback = {},
        const UeGenerationTraits& traits = kUe5Traits);
    ~UeProcessEventHook();

    UeProcessEventHook(const UeProcessEventHook&) = delete;
    UeProcessEventHook& operator=(const UeProcessEventHook&) = delete;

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
