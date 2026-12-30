#pragma once

#include <abc/hook_manager.hpp>
#include <abc/ue/game_tick_hook.hpp>
#include <abc/ue/profile_runtime.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue {

class UeTickAdapter final {
public:
    using TickCallback = std::function<void(double)>;

    UeTickAdapter(
        std::shared_ptr<UeProfileRuntime> profile_runtime,
        std::shared_ptr<HookManager> hooks);
    ~UeTickAdapter();

    UeTickAdapter(const UeTickAdapter&) = delete;
    UeTickAdapter& operator=(const UeTickAdapter&) = delete;

    [[nodiscard]] bool Start();
    [[nodiscard]] bool RetryProfileHooks();
    bool Stop(std::chrono::milliseconds timeout = std::chrono::seconds(5)) noexcept;

    void SetTickCallback(TickCallback callback);
    bool ClearTickCallback(std::chrono::milliseconds timeout = std::chrono::seconds(2)) noexcept;

    [[nodiscard]] bool Started() const noexcept;
    [[nodiscard]] std::vector<HookRecordView> HookSnapshot() const;
    [[nodiscard]] const std::shared_ptr<UeProfileRuntime>& ProfileRuntime() const noexcept {
        return profile_runtime_;
    }

private:
    void OnGameTick(double delta_seconds);
    [[nodiscard]] bool TryStartGameTickLocked();

    std::shared_ptr<UeProfileRuntime> profile_runtime_;
    std::shared_ptr<HookManager> hooks_;
    mutable std::mutex mutex_;
    std::unique_ptr<GameTickHook> game_tick_hook_;
    mutable std::mutex callback_mutex_;
    TickCallback tick_callback_;
};

}  // namespace ue
ABC_NAMESPACE_END
