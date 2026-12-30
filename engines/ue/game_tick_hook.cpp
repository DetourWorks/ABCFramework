#include <abc/ue/game_tick_hook.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace ue {
namespace {

inline constexpr std::uint64_t kGeneration = 1;

} // namespace

class GameTickHook::Impl final {
  public:
    using TickFunction = void(__fastcall *)(void *, float, bool);

    Impl(std::shared_ptr<HookManager> hooks, Callback callback, const UeGenerationTraits &traits)
        : hooks_(hooks ? std::move(hooks) : std::make_shared<HookManager>(CreateMinHookBackend())),
          owner_(std::string(ABC_BRAND_SERVICE_PFX) + std::string(traits.framework_feature)),
          callback_(std::move(callback)) {
        if (!callback_)
            throw std::invalid_argument("GameTickHook requires callback");
    }

    bool Start(void *target) {
        std::scoped_lock stop_lock(stop_mutex_);
        if (target == nullptr || started_.load(std::memory_order_acquire))
            return false;
        if (owner_registered_)
            return false;
        std::scoped_lock process_lock(process_mutex_);
        if (active_.load(std::memory_order_acquire) != nullptr)
            return false;
        original_ = nullptr;
        if (!hooks_->Create(owner_, kGeneration, "game-tick", target,
                            reinterpret_cast<void *>(&TickThunk),
                            reinterpret_cast<void **>(&original_), 10000, false, &hook_id_)) {
            return false;
        }
        owner_registered_ = true;
        passthrough_.store(original_, std::memory_order_release);
        active_.store(this, std::memory_order_release);
        if (!hooks_->EnableOwner(owner_, kGeneration)) {
            active_.store(nullptr, std::memory_order_release);
            if (hooks_->RemoveOwner(owner_, kGeneration))
                owner_registered_ = false;
            original_ = nullptr;
            return false;
        }
        target_ = target;
        started_.store(true, std::memory_order_release);
        return true;
    }

    bool Stop(std::chrono::milliseconds timeout) noexcept {
        std::scoped_lock stop_lock(stop_mutex_);
        if (!owner_registered_)
            return true;
        if (started_.load(std::memory_order_acquire)) {
            if (!hooks_->DisableOwner(owner_, kGeneration))
                return false;
            started_.store(false, std::memory_order_release);
        }
        const auto bounded_timeout = (std::max)(timeout, std::chrono::milliseconds::zero());
        if (!hooks_->RemoveOwner(owner_, kGeneration, bounded_timeout))
            return false;
        {
            std::scoped_lock process_lock(process_mutex_);
            Impl *expected = this;
            static_cast<void>(
                active_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel));
        }
        owner_registered_ = false;
        original_ = nullptr;
        target_ = nullptr;
        return true;
    }

    bool Started() const noexcept {
        return started_.load(std::memory_order_acquire);
    }
    std::vector<HookRecordView> Snapshot() const {
        return hooks_->Snapshot();
    }

  private:
    static void __fastcall TickThunk(void *self_pointer, float delta_seconds, bool idle) {
        Impl *self{};
        TickFunction original{};
        HookManager::CallbackLease lease;
        {
            // Every owner pointer leaving this block has an admitted lease.
            // Stop clears active_ under this lock after the callback drain.
            std::scoped_lock process_lock(process_mutex_);
            self = active_.load(std::memory_order_acquire);
            if (self != nullptr && self->original_ != nullptr) {
                lease = self->hooks_->AcquireCallback(self->hook_id_);
                if (lease)
                    original = self->original_;
                else
                    self = nullptr;
            }
            if (self == nullptr)
                original = passthrough_.load(std::memory_order_acquire);
        }
        if (original == nullptr)
            return;
        original(self_pointer, delta_seconds, idle);
        if (!lease || self == nullptr)
            return;
        try {
            self->callback_(static_cast<double>(delta_seconds));
        } catch (...) {
        }
    }

    std::shared_ptr<HookManager> hooks_;
    std::string owner_;
    std::uint64_t hook_id_{};
    Callback callback_;
    TickFunction original_{};
    void *target_{};
    std::atomic_bool started_{};
    bool owner_registered_{};
    std::mutex stop_mutex_;
    static std::atomic<Impl *> active_;
    static std::atomic<TickFunction> passthrough_;
    static std::mutex process_mutex_;
};

std::atomic<GameTickHook::Impl *> GameTickHook::Impl::active_{};
std::atomic<GameTickHook::Impl::TickFunction> GameTickHook::Impl::passthrough_{};
std::mutex GameTickHook::Impl::process_mutex_;

GameTickHook::GameTickHook(Callback callback, const UeGenerationTraits &traits)
    : GameTickHook(CreateMinHookBackend(), std::move(callback), traits) {}

GameTickHook::GameTickHook(std::unique_ptr<HookBackend> backend, Callback callback,
                           const UeGenerationTraits &traits)
    : impl_(std::make_unique<Impl>(std::make_shared<HookManager>(std::move(backend)),
                                   std::move(callback), traits)) {}

GameTickHook::GameTickHook(std::shared_ptr<HookManager> hooks, Callback callback,
                           const UeGenerationTraits &traits)
    : impl_(std::make_unique<Impl>(std::move(hooks), std::move(callback), traits)) {}

GameTickHook::~GameTickHook() {
    if (impl_ != nullptr && !impl_->Stop(std::chrono::milliseconds::zero())) {
        // Keep the generation mapped while a detour or callback can still
        // reach its active instance.
        static_cast<void>(impl_.release());
    }
}

bool GameTickHook::Start(void *target) {
    return impl_->Start(target);
}
bool GameTickHook::Stop(std::chrono::milliseconds timeout) noexcept {
    return impl_->Stop(timeout);
}
bool GameTickHook::Started() const noexcept {
    return impl_->Started();
}
std::vector<HookRecordView> GameTickHook::Snapshot() const {
    return impl_->Snapshot();
}

} // namespace ue
ABC_NAMESPACE_END
