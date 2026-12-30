#pragma once
#include <abc/brand_config.hpp>

#include <abc/hook_manager.hpp>
#include <abc/ue/traits.hpp>

#include <chrono>
#include <functional>
#include <memory>

ABC_NAMESPACE_BEGIN
namespace ue {

class GameTickHook final {
  public:
    using Callback = std::function<void(double)>;

    explicit GameTickHook(Callback callback, const UeGenerationTraits &traits = kUe5Traits);
    GameTickHook(std::unique_ptr<HookBackend> backend, Callback callback,
                 const UeGenerationTraits &traits = kUe5Traits);
    GameTickHook(std::shared_ptr<HookManager> hooks, Callback callback,
                 const UeGenerationTraits &traits = kUe5Traits);
    ~GameTickHook();

    GameTickHook(const GameTickHook &) = delete;
    GameTickHook &operator=(const GameTickHook &) = delete;

    [[nodiscard]] bool Start(void *target);
    // Disables new detour entries, then drains callbacks within timeout. A
    // false result leaves the hook generation intact for quarantine and may
    // be retried after disable succeeds or an in-flight callback exits.
    bool Stop(std::chrono::milliseconds timeout = std::chrono::seconds(5)) noexcept;
    [[nodiscard]] bool Started() const noexcept;
    [[nodiscard]] std::vector<HookRecordView> Snapshot() const;

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ue
ABC_NAMESPACE_END
