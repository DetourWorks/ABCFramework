#include <abc/ue/tick_adapter.hpp>

#include <utility>

ABC_NAMESPACE_BEGIN
namespace ue {

UeTickAdapter::UeTickAdapter(
    std::shared_ptr<UeProfileRuntime> profile_runtime,
    std::shared_ptr<HookManager> hooks)
    : profile_runtime_(std::move(profile_runtime)),
      hooks_(std::move(hooks)) {}

UeTickAdapter::~UeTickAdapter() {
    static_cast<void>(Stop(std::chrono::seconds(2)));
}

void UeTickAdapter::OnGameTick(double delta_seconds) {
    TickCallback callback;
    {
        std::scoped_lock lock(callback_mutex_);
        callback = tick_callback_;
    }
    if (callback) {
        callback(delta_seconds);
    }
}

bool UeTickAdapter::TryStartGameTickLocked() {
    if (game_tick_hook_ != nullptr && game_tick_hook_->Started()) return true;
    if (profile_runtime_ == nullptr) return false;

    const auto& traits = profile_runtime_->Options().traits;
    const auto snapshot = profile_runtime_->Snapshot();
    const auto* symbol = snapshot.resolution.FindSymbol(traits.game_tick_symbol);
    if (symbol == nullptr || !symbol->Available() || symbol->address == 0) {
        return false;
    }

    auto hook = std::make_unique<GameTickHook>(
        hooks_,
        [this](double delta) { OnGameTick(delta); },
        traits);
    if (!hook->Start(reinterpret_cast<void*>(symbol->address))) {
        return false;
    }
    game_tick_hook_ = std::move(hook);
    return true;
}

bool UeTickAdapter::Start() {
    std::scoped_lock lock(mutex_);
    return TryStartGameTickLocked();
}

bool UeTickAdapter::RetryProfileHooks() {
    if (profile_runtime_ != nullptr) {
        static_cast<void>(profile_runtime_->RevalidateDeferred());
    }
    std::scoped_lock lock(mutex_);
    return TryStartGameTickLocked();
}

bool UeTickAdapter::Stop(std::chrono::milliseconds timeout) noexcept {
    try {
        std::unique_ptr<GameTickHook> hook;
        {
            std::scoped_lock lock(mutex_);
            hook = std::move(game_tick_hook_);
        }
        {
            std::scoped_lock lock(callback_mutex_);
            tick_callback_ = {};
        }
        if (hook == nullptr) return true;
        return hook->Stop(timeout);
    } catch (...) {
        return false;
    }
}

void UeTickAdapter::SetTickCallback(TickCallback callback) {
    std::scoped_lock lock(callback_mutex_);
    tick_callback_ = std::move(callback);
}

bool UeTickAdapter::ClearTickCallback(std::chrono::milliseconds) noexcept {
    try {
        std::scoped_lock lock(callback_mutex_);
        tick_callback_ = {};
        return true;
    } catch (...) {
        return false;
    }
}

bool UeTickAdapter::Started() const noexcept {
    std::scoped_lock lock(mutex_);
    return game_tick_hook_ != nullptr && game_tick_hook_->Started();
}

std::vector<HookRecordView> UeTickAdapter::HookSnapshot() const {
    std::scoped_lock lock(mutex_);
    if (game_tick_hook_ == nullptr) return {};
    return game_tick_hook_->Snapshot();
}

}  // namespace ue
ABC_NAMESPACE_END
