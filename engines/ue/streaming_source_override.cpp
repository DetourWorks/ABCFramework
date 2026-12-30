#include <abc/ue/streaming_source_override.hpp>

#include <abc/hook_manager.hpp>

#include <atomic>
#include <chrono>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace ue {
namespace {

inline constexpr std::uint64_t kGeneration = 1;

// PlayerController streaming source update:
//   UE4: void(object, float location[3], float rotation[3])
//   UE5: void(object, double location[3], double rotation[3])
using StreamingSourceFloat32Fn = void(__fastcall*)(void*, float*, float*);
using StreamingSourceFloat64Fn = void(__fastcall*)(void*, double*, double*);

constexpr std::size_t SlotIndex(UeVectorPrecision precision) noexcept {
    return precision == UeVectorPrecision::Float32 ? 0U : 1U;
}

}  // namespace

struct UeStreamingSourceOverride::Impl final {
public:
    explicit Impl(std::shared_ptr<HookManager> hooks, const UeGenerationTraits& traits)
        : hooks_(hooks ? std::move(hooks) : std::make_shared<HookManager>(CreateMinHookBackend())),
          precision_(traits.vector_precision),
          owner_(std::string(ABC_BRAND_SERVICE_PFX) + std::string(traits.streaming_source_feature)),
          label_(traits.streaming_source_label) {}

    ~Impl() = default;

    bool Install(std::uintptr_t controller, std::uintptr_t streaming_source) {
        if (controller == 0 || streaming_source == 0) return false;
        std::scoped_lock stop_lock(stop_mutex_);
        const auto target = reinterpret_cast<void*>(streaming_source);
        if (owner_registered_) {
            // A different function is a different streaming source implementation and
            // the caller has to decide; the existing hook stays untouched.
            if (target_ != target) return false;
            controller_.store(controller, std::memory_order_release);
            return true;
        }
        const std::size_t slot = SlotIndex(precision_);
        std::scoped_lock process_lock(process_mutex_[slot]);
        if (active_[slot].load(std::memory_order_acquire) != nullptr) return false;
        original_ = nullptr;
        void* detour = precision_ == UeVectorPrecision::Float32
            ? reinterpret_cast<void*>(&StreamingSourceThunk<float>)
            : reinterpret_cast<void*>(&StreamingSourceThunk<double>);
        if (!hooks_->Create(
                owner_, kGeneration, label_, target, detour,
                &original_, 0, false, &hook_id_)) {
            return false;
        }
        owner_registered_ = true;
        passthrough_[slot].store(original_, std::memory_order_release);
        controller_.store(controller, std::memory_order_release);
        active_[slot].store(this, std::memory_order_release);
        if (!hooks_->EnableOwner(owner_, kGeneration)) {
            active_[slot].store(nullptr, std::memory_order_release);
            if (hooks_->RemoveOwner(owner_, kGeneration)) owner_registered_ = false;
            original_ = nullptr;
            return false;
        }
        target_ = target;
        return true;
    }

    bool Remove() noexcept {
        std::scoped_lock stop_lock(stop_mutex_);
        active_flag_.store(false, std::memory_order_release);
        if (!owner_registered_) return true;
        if (!hooks_->DisableOwner(owner_, kGeneration) ||
            !hooks_->RemoveOwner(owner_, kGeneration)) return false;
        owner_registered_ = false;
        const std::size_t slot = SlotIndex(precision_);
        {
            std::scoped_lock process_lock(process_mutex_[slot]);
            Impl* expected = this;
            static_cast<void>(active_[slot].compare_exchange_strong(
                expected, nullptr, std::memory_order_acq_rel));
        }
        original_ = nullptr;
        target_ = nullptr;
        controller_.store(0, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool Installed() const noexcept {
        return owner_registered_ && target_ != nullptr;
    }

    [[nodiscard]] std::uintptr_t Controller() const noexcept {
        return controller_.load(std::memory_order_acquire);
    }

    void SetOverride(
        const Position& position, const Position& rotation, bool redirect_rotation,
        std::chrono::milliseconds duration) {
        std::scoped_lock lock(override_mutex_);
        position_ = position;
        rotation_ = rotation;
        redirect_rotation_ = redirect_rotation;
        deadline_ = duration.count() > 0
            ? std::chrono::steady_clock::now() + duration
            : std::chrono::steady_clock::time_point::max();
        active_flag_.store(true, std::memory_order_release);
    }

    void ClearOverride() noexcept {
        active_flag_.store(false, std::memory_order_release);
        std::scoped_lock lock(override_mutex_);
        deadline_ = std::chrono::steady_clock::time_point::min();
    }

    [[nodiscard]] bool Active() const noexcept {
        return active_flag_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::chrono::milliseconds Remaining(
        std::chrono::steady_clock::time_point now) const noexcept {
        if (!Active()) return std::chrono::milliseconds::zero();
        std::scoped_lock lock(override_mutex_);
        if (deadline_ == std::chrono::steady_clock::time_point::max()) {
            return std::chrono::milliseconds::max();
        }
        const auto remaining = deadline_ - now;
        return remaining <= std::chrono::steady_clock::duration::zero()
            ? std::chrono::milliseconds::zero()
            : std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
    }

    void Expire(std::chrono::steady_clock::time_point now) noexcept {
        if (!Active()) return;
        std::scoped_lock lock(override_mutex_);
        if (deadline_ != std::chrono::steady_clock::time_point::max() && now >= deadline_) {
            active_flag_.store(false, std::memory_order_release);
        }
    }

private:
    template <typename Scalar>
    static void __fastcall StreamingSourceThunk(
        void* object, Scalar* location, Scalar* rotation) {
        using Fn = void(__fastcall*)(void*, Scalar*, Scalar*);
        constexpr std::size_t slot = sizeof(Scalar) == sizeof(float) ? 0U : 1U;
        Impl* self{};
        Fn original{};
        HookManager::CallbackLease lease;
        {
            // The lifecycle drain keeps the owner alive while a successful
            // callback lease is using its override state.
            std::scoped_lock process_lock(process_mutex_[slot]);
            self = active_[slot].load(std::memory_order_acquire);
            if (self != nullptr && self->original_ != nullptr) {
                lease = self->hooks_->AcquireCallback(self->hook_id_);
                if (lease) original = reinterpret_cast<Fn>(self->original_);
                else self = nullptr;
            }
            if (self == nullptr) {
                original = reinterpret_cast<Fn>(passthrough_[slot].load(std::memory_order_acquire));
            }
        }
        if (original == nullptr) return;
        if (!lease || self == nullptr) {
            original(object, location, rotation);
            return;
        }
        Position position{};
        Position override_rotation{};
        bool redirect = false;
        bool redirect_rotation = false;
        {
            std::scoped_lock lock(self->override_mutex_);
            redirect = self->active_flag_.load(std::memory_order_acquire) &&
                object == reinterpret_cast<void*>(
                    self->controller_.load(std::memory_order_acquire));
            if (redirect) {
                position = self->position_;
                override_rotation = self->rotation_;
                redirect_rotation = self->redirect_rotation_;
            }
        }
        try {
            original(object, location, rotation);
        } catch (...) {
        }
        // The game keeps its own bookkeeping from the original call; only the location
        // the world streams around is rewritten.
        if (redirect && location != nullptr && rotation != nullptr) {
            for (std::size_t axis = 0; axis != position.size(); ++axis) {
                location[axis] = static_cast<Scalar>(position[axis]);
                if (redirect_rotation) rotation[axis] = static_cast<Scalar>(override_rotation[axis]);
            }
        }
    }

    std::shared_ptr<HookManager> hooks_;
    UeVectorPrecision precision_{UeVectorPrecision::Float64};
    std::string owner_;
    std::string label_;
    std::uint64_t hook_id_{};
    void* original_{};
    void* target_{};
    std::atomic<std::uintptr_t> controller_{};
    std::atomic_bool active_flag_{};
    mutable std::mutex override_mutex_;
    Position position_{};
    Position rotation_{};
    bool redirect_rotation_{};
    std::chrono::steady_clock::time_point deadline_{
        std::chrono::steady_clock::time_point::min()};
    bool owner_registered_{};
    std::mutex stop_mutex_;
    static std::array<std::atomic<Impl*>, 2> active_;
    static std::array<std::atomic<void*>, 2> passthrough_;
    static std::array<std::mutex, 2> process_mutex_;
};

std::array<std::atomic<UeStreamingSourceOverride::Impl*>, 2> UeStreamingSourceOverride::Impl::active_{};
std::array<std::atomic<void*>, 2> UeStreamingSourceOverride::Impl::passthrough_{};
std::array<std::mutex, 2> UeStreamingSourceOverride::Impl::process_mutex_{};

UeStreamingSourceOverride::UeStreamingSourceOverride(
    std::shared_ptr<HookManager> hooks, const UeGenerationTraits& traits)
    : impl_(std::make_unique<Impl>(std::move(hooks), traits)) {}

UeStreamingSourceOverride::~UeStreamingSourceOverride() {
    if (impl_ && !impl_->Remove()) static_cast<void>(impl_.release());
}

bool UeStreamingSourceOverride::Install(
    std::uintptr_t controller, std::uintptr_t streaming_source) {
    return impl_->Install(controller, streaming_source);
}

void UeStreamingSourceOverride::Remove() noexcept { static_cast<void>(impl_->Remove()); }

bool UeStreamingSourceOverride::Installed() const noexcept { return impl_->Installed(); }

std::uintptr_t UeStreamingSourceOverride::Controller() const noexcept {
    return impl_->Controller();
}

void UeStreamingSourceOverride::SetOverride(
    const Position& position, const Position& rotation, bool redirect_rotation,
    std::chrono::milliseconds duration) {
    impl_->SetOverride(position, rotation, redirect_rotation, duration);
}

void UeStreamingSourceOverride::ClearOverride() noexcept { impl_->ClearOverride(); }

bool UeStreamingSourceOverride::Active() const noexcept { return impl_->Active(); }

std::chrono::milliseconds UeStreamingSourceOverride::Remaining(
    std::chrono::steady_clock::time_point now) const noexcept {
    return impl_->Remaining(now);
}

void UeStreamingSourceOverride::Expire(std::chrono::steady_clock::time_point now) noexcept {
    impl_->Expire(now);
}

}  // namespace ue
ABC_NAMESPACE_END
