#include <abc/ue/process_event_hook.hpp>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace ue {
namespace {

inline constexpr std::uint64_t kGeneration = 1;

}  // namespace

class UeProcessEventHook::Impl final {
public:
    using ProcessEventFunction = void(__fastcall*)(void*, void*, void*);

    Impl(std::shared_ptr<HookManager> hooks, Callback callback,
         PreCallback pre_callback, const UeGenerationTraits& traits)
        : hooks_(hooks ? std::move(hooks) : std::make_shared<HookManager>(CreateMinHookBackend())),
          owner_(std::string(ABC_BRAND_SERVICE_PFX) + std::string(traits.process_event_feature)),
          callback_(std::move(callback)),
          pre_callback_(std::move(pre_callback)) {
        if (!callback_) throw std::invalid_argument("UeProcessEventHook requires callback");
        original_invoker_ = [this](
            const std::uintptr_t object,
            const std::uintptr_t function,
            void* const parameters,
            const std::size_t) {
            const ProcessEventFunction original = original_;
            if (original == nullptr || object == 0 || function == 0) return false;
            original(
                reinterpret_cast<void*>(object),
                reinterpret_cast<void*>(function),
                parameters);
            return true;
        };
    }

    bool Start(void* target) {
        std::scoped_lock stop_lock(stop_mutex_);
        if (target == nullptr || started_.load(std::memory_order_acquire)) return false;
        if (owner_registered_) return false;
        std::scoped_lock process_lock(process_mutex_);
        if (active_.load(std::memory_order_acquire) != nullptr) return false;
        original_ = nullptr;
        if (!hooks_->Create(
                owner_, kGeneration, "process-event", target,
                reinterpret_cast<void*>(&ProcessEventThunk),
                reinterpret_cast<void**>(&original_), 10000, false, &hook_id_)) {
            return false;
        }
        owner_registered_ = true;
        passthrough_.store(
            original_,
            std::memory_order_release);
        callback_hooks_.store(hooks_.get(), std::memory_order_release);
        callback_id_.store(hook_id_, std::memory_order_release);
        active_.store(this, std::memory_order_release);
        if (!hooks_->EnableOwner(owner_, kGeneration)) {
            if (hooks_->RemoveOwner(owner_, kGeneration)) {
                callback_id_.store(0, std::memory_order_release);
                callback_hooks_.store(nullptr, std::memory_order_release);
                owner_registered_ = false;
                Impl* expected = this;
                static_cast<void>(active_.compare_exchange_strong(
                    expected, nullptr, std::memory_order_acq_rel));
                original_ = nullptr;
            }
            return false;
        }
        target_ = target;
        started_.store(true, std::memory_order_release);
        return true;
    }

    bool Stop(const std::chrono::milliseconds timeout) noexcept {
        std::scoped_lock stop_lock(stop_mutex_);
        static_cast<void>(started_.exchange(false, std::memory_order_acq_rel));
        if (!owner_registered_) return true;
        const auto bounded_timeout =
            (std::max)(timeout, std::chrono::milliseconds::zero());
        static_cast<void>(hooks_->DisableOwner(owner_, kGeneration));
        if (!hooks_->RemoveOwner(owner_, kGeneration, bounded_timeout)) return false;
        {
            std::scoped_lock process_lock(process_mutex_);
            Impl* expected = this;
            static_cast<void>(active_.compare_exchange_strong(
                expected, nullptr, std::memory_order_acq_rel));
            callback_id_.store(0, std::memory_order_release);
            callback_hooks_.store(nullptr, std::memory_order_release);
        }
        owner_registered_ = false;
        original_ = nullptr;
        target_ = nullptr;
        return true;
    }

    [[nodiscard]] bool Started() const noexcept {
        return started_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::vector<HookRecordView> Snapshot() const {
        return hooks_->Snapshot();
    }

private:
    static void __fastcall ProcessEventThunk(
        void* object,
        void* function,
        void* parameters) {
        // The process manager outlives session owners. Acquire its cached node
        // lease before reading the active owner; Stop clears that owner after drain.
        HookManager* const hooks = callback_hooks_.load(std::memory_order_acquire);
        auto lease = hooks
            ? hooks->AcquireCallback(callback_id_.load(std::memory_order_acquire))
            : HookManager::CallbackLease{};
        Impl* const self = lease ? active_.load(std::memory_order_acquire) : nullptr;
        const ProcessEventFunction original = self != nullptr
            ? self->original_ : passthrough_.load(std::memory_order_acquire);

        if (original == nullptr) return;
        if (self != nullptr && self->pre_callback_) {
            try {
                self->pre_callback_(
                    reinterpret_cast<std::uintptr_t>(object),
                    reinterpret_cast<std::uintptr_t>(function), parameters);
            } catch (...) {
            }
        }
        original(object, function, parameters);
        if (self == nullptr) return;
        try {
            self->callback_(
                reinterpret_cast<std::uintptr_t>(object),
                reinterpret_cast<std::uintptr_t>(function),
                parameters,
                self->original_invoker_);
        } catch (...) {
        }
    }

    std::shared_ptr<HookManager> hooks_;
    std::string owner_;
    Callback callback_;
    PreCallback pre_callback_;
    UeProcessEventInvoker original_invoker_;
    ProcessEventFunction original_{};
    void* target_{};
    std::uint64_t hook_id_{};
    std::atomic_bool started_{};
    bool owner_registered_{};
    std::mutex stop_mutex_;
    static std::atomic<Impl*> active_;
    static std::atomic<HookManager*> callback_hooks_;
    static std::atomic<std::uint64_t> callback_id_;
    static std::atomic<ProcessEventFunction> passthrough_;
    static std::mutex process_mutex_;
};

std::atomic<UeProcessEventHook::Impl*> UeProcessEventHook::Impl::active_{};
std::atomic<HookManager*> UeProcessEventHook::Impl::callback_hooks_{};
std::atomic<std::uint64_t> UeProcessEventHook::Impl::callback_id_{};
std::atomic<UeProcessEventHook::Impl::ProcessEventFunction>
    UeProcessEventHook::Impl::passthrough_{};
std::mutex UeProcessEventHook::Impl::process_mutex_;

UeProcessEventHook::UeProcessEventHook(
    Callback callback, PreCallback pre_callback, const UeGenerationTraits& traits)
    : UeProcessEventHook(
          CreateMinHookBackend(), std::move(callback), std::move(pre_callback), traits) {}

UeProcessEventHook::UeProcessEventHook(
    std::unique_ptr<HookBackend> backend,
    Callback callback, PreCallback pre_callback, const UeGenerationTraits& traits)
    : impl_(std::make_unique<Impl>(
          std::make_shared<HookManager>(std::move(backend)), std::move(callback),
          std::move(pre_callback), traits)) {}

UeProcessEventHook::UeProcessEventHook(
    std::shared_ptr<HookManager> hooks,
    Callback callback, PreCallback pre_callback, const UeGenerationTraits& traits)
    : impl_(std::make_unique<Impl>(
          std::move(hooks), std::move(callback), std::move(pre_callback), traits)) {}

UeProcessEventHook::~UeProcessEventHook() {
    if (impl_ != nullptr && !impl_->Stop(std::chrono::milliseconds::zero())) {
        static_cast<void>(impl_.release());
    }
}

bool UeProcessEventHook::Start(void* target) {
    return impl_->Start(target);
}

bool UeProcessEventHook::Stop(const std::chrono::milliseconds timeout) noexcept {
    return impl_->Stop(timeout);
}

bool UeProcessEventHook::Started() const noexcept {
    return impl_->Started();
}

std::vector<HookRecordView> UeProcessEventHook::Snapshot() const {
    return impl_->Snapshot();
}

}  // namespace ue
ABC_NAMESPACE_END
