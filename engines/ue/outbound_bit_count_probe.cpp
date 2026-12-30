#include <abc/ue/outbound_bit_count_probe.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace ue {
namespace {

inline constexpr std::uint64_t kGeneration = 1;

}  // namespace

class UeOutboundBitCountProbe::Impl final {
public:
    explicit Impl(std::shared_ptr<HookManager> hooks, const UeGenerationTraits& traits)
        : hooks_(hooks ? std::move(hooks) : std::make_shared<HookManager>(CreateMinHookBackend())),
          owner_(std::string(ABC_BRAND_SERVICE_PFX) + std::string(traits.outbound_bit_count_feature)),
          label_(traits.outbound_bit_count_label) {}

    bool Start(void* target) {
        std::scoped_lock stop_lock(stop_mutex_);
        if (target == nullptr || started_.load(std::memory_order_acquire)) return false;
        if (owner_registered_) return false;
        std::scoped_lock process_lock(process_mutex_);
        if (active_.load(std::memory_order_acquire) != nullptr) return false;

        original_ = nullptr;
        if (!hooks_->Create(
                owner_, kGeneration, label_, target,
                reinterpret_cast<void*>(&TargetThunk), reinterpret_cast<void**>(&original_), 0, false, &hook_id_)) {
            return false;
        }
        owner_registered_ = true;
        passthrough_.store(original_, std::memory_order_release);
        ResetMetadata();
        active_.store(this, std::memory_order_release);
        if (!hooks_->EnableOwner(owner_, kGeneration)) {
            active_.store(nullptr, std::memory_order_release);
            if (hooks_->RemoveOwner(owner_, kGeneration)) owner_registered_ = false;
            original_ = nullptr;
            return false;
        }
        started_.store(true, std::memory_order_release);
        return true;
    }

    bool Stop(std::chrono::milliseconds timeout) noexcept {
        std::scoped_lock stop_lock(stop_mutex_);
        if (!owner_registered_) return true;
        const bool was_started = started_.load(std::memory_order_acquire);
        if (was_started) {
            if (!hooks_->DisableOwner(owner_, kGeneration)) return false;
            started_.store(false, std::memory_order_release);
        }
        const auto bounded_timeout =
            (std::max)(timeout, std::chrono::milliseconds::zero());
        if (!hooks_->RemoveOwner(owner_, kGeneration, bounded_timeout)) return false;
        {
            std::scoped_lock process_lock(process_mutex_);
            Impl* expected = this;
            static_cast<void>(active_.compare_exchange_strong(
                expected, nullptr, std::memory_order_acq_rel));
        }
        owner_registered_ = false;
        original_ = nullptr;
        return true;
    }

    [[nodiscard]] bool Started() const noexcept {
        return started_.load(std::memory_order_acquire);
    }

    [[nodiscard]] UeOutboundBitCountProbeSnapshot Snapshot() const noexcept {
        return {
            Started(),
            call_count_.load(std::memory_order_relaxed),
            successful_result_count_.load(std::memory_order_relaxed),
            error_result_count_.load(std::memory_order_relaxed),
            input_nonzero_bit_count_call_count_.load(std::memory_order_relaxed),
            output_nonzero_bit_count_call_count_.load(std::memory_order_relaxed),
            null_input_data_count_.load(std::memory_order_relaxed),
            null_output_data_count_.load(std::memory_order_relaxed),
            same_data_pointer_result_count_.load(std::memory_order_relaxed),
            invalid_input_argument_count_.load(std::memory_order_relaxed),
            invalid_output_result_count_.load(std::memory_order_relaxed),
            result_pointer_mismatch_count_.load(std::memory_order_relaxed),
            unexpected_error_value_count_.load(std::memory_order_relaxed),
            aggregate_overflow_count_.load(std::memory_order_relaxed),
            maximum_input_bit_count_.load(std::memory_order_relaxed),
            maximum_output_bit_count_.load(std::memory_order_relaxed),
            input_ceil_byte_total_.load(std::memory_order_relaxed),
            output_ceil_byte_total_.load(std::memory_order_relaxed),
        };
    }

private:
    static bool SaturatingAdd(
        std::atomic<std::uint64_t>& counter, const std::uint64_t amount) noexcept {
        if (amount == 0U) return false;
        constexpr std::uint64_t kMaximum = (std::numeric_limits<std::uint64_t>::max)();
        std::uint64_t current = counter.load(std::memory_order_relaxed);
        for (;;) {
            if (amount > kMaximum - current) {
                if (current == kMaximum) return true;
                if (counter.compare_exchange_weak(
                        current, kMaximum, std::memory_order_relaxed,
                        std::memory_order_relaxed)) {
                    return true;
                }
                continue;
            }
            if (counter.compare_exchange_weak(
                    current, current + amount, std::memory_order_relaxed,
                    std::memory_order_relaxed)) {
                return false;
            }
        }
    }

    void ResetMetadata() noexcept {
        call_count_.store(0U, std::memory_order_relaxed);
        successful_result_count_.store(0U, std::memory_order_relaxed);
        error_result_count_.store(0U, std::memory_order_relaxed);
        input_nonzero_bit_count_call_count_.store(0U, std::memory_order_relaxed);
        output_nonzero_bit_count_call_count_.store(0U, std::memory_order_relaxed);
        null_input_data_count_.store(0U, std::memory_order_relaxed);
        null_output_data_count_.store(0U, std::memory_order_relaxed);
        same_data_pointer_result_count_.store(0U, std::memory_order_relaxed);
        invalid_input_argument_count_.store(0U, std::memory_order_relaxed);
        invalid_output_result_count_.store(0U, std::memory_order_relaxed);
        result_pointer_mismatch_count_.store(0U, std::memory_order_relaxed);
        unexpected_error_value_count_.store(0U, std::memory_order_relaxed);
        aggregate_overflow_count_.store(0U, std::memory_order_relaxed);
        maximum_input_bit_count_.store(0U, std::memory_order_relaxed);
        maximum_output_bit_count_.store(0U, std::memory_order_relaxed);
        input_ceil_byte_total_.store(0U, std::memory_order_relaxed);
        output_ceil_byte_total_.store(0U, std::memory_order_relaxed);
    }

    static void UpdateMaximum(
        std::atomic<std::uint32_t>& maximum,
        const std::uint32_t value) noexcept {
        std::uint32_t observed = maximum.load(std::memory_order_relaxed);
        while (observed < value &&
               !maximum.compare_exchange_weak(
                   observed, value, std::memory_order_relaxed,
                   std::memory_order_relaxed)) {
        }
    }

    bool RecordBitCount(
        const std::int32_t bit_count,
        std::atomic<std::uint64_t>& nonzero_count,
        std::atomic<std::uint32_t>& maximum,
        std::atomic<std::uint64_t>& ceil_byte_total) noexcept {
        if (bit_count <= 0) return false;
        const auto positive_bit_count = static_cast<std::uint32_t>(bit_count);
        bool overflowed = SaturatingAdd(nonzero_count, 1U);
        const std::uint64_t ceil_byte_count =
            (static_cast<std::uint64_t>(positive_bit_count) + 7U) / 8U;
        overflowed = SaturatingAdd(ceil_byte_total, ceil_byte_count) || overflowed;
        UpdateMaximum(maximum, positive_bit_count);
        return overflowed;
    }

    void Record(
        const void* const input_data,
        const std::int32_t input_bit_count,
        const UePacketHandlerOutgoingTransformResult* const result,
        const UePacketHandlerOutgoingTransformResult* const returned_result) noexcept {
        bool overflowed = SaturatingAdd(call_count_, 1U);
        overflowed = RecordBitCount(
            input_bit_count, input_nonzero_bit_count_call_count_, maximum_input_bit_count_,
            input_ceil_byte_total_) || overflowed;
        if (input_data == nullptr) {
            overflowed = SaturatingAdd(null_input_data_count_, 1U) || overflowed;
        }
        if (input_bit_count < 0 || (input_bit_count > 0 && input_data == nullptr)) {
            overflowed = SaturatingAdd(invalid_input_argument_count_, 1U) || overflowed;
        }
        if (returned_result != result) {
            overflowed = SaturatingAdd(result_pointer_mismatch_count_, 1U) || overflowed;
        }

        if (result == nullptr) {
            overflowed = SaturatingAdd(null_output_data_count_, 1U) || overflowed;
            overflowed = SaturatingAdd(invalid_output_result_count_, 1U) || overflowed;
        } else {
            const void* const output_data = result->data;
            const std::int32_t output_bit_count = result->bit_count;
            const std::uint8_t error = result->error;
            overflowed = RecordBitCount(
                output_bit_count, output_nonzero_bit_count_call_count_, maximum_output_bit_count_,
                output_ceil_byte_total_) || overflowed;
            if (output_data == nullptr) {
                overflowed = SaturatingAdd(null_output_data_count_, 1U) || overflowed;
            }
            if (input_data != nullptr && output_data == input_data) {
                overflowed = SaturatingAdd(same_data_pointer_result_count_, 1U) || overflowed;
            }
            if (error == 0U) {
                overflowed = SaturatingAdd(successful_result_count_, 1U) || overflowed;
                if (output_bit_count < 0 || (output_bit_count > 0 && output_data == nullptr)) {
                    overflowed = SaturatingAdd(invalid_output_result_count_, 1U) || overflowed;
                }
            } else {
                overflowed = SaturatingAdd(error_result_count_, 1U) || overflowed;
                if (error != 1U) {
                    overflowed = SaturatingAdd(unexpected_error_value_count_, 1U) || overflowed;
                }
                if (output_data != nullptr || output_bit_count != 0) {
                    overflowed = SaturatingAdd(invalid_output_result_count_, 1U) || overflowed;
                }
            }
        }
        if (overflowed) {
            static_cast<void>(SaturatingAdd(aggregate_overflow_count_, 1U));
        }
    }

    static UePacketHandlerOutgoingTransformResult* __fastcall TargetThunk(
        void* handler,
        UePacketHandlerOutgoingTransformResult* result,
        const void* input_data,
        std::int32_t input_bit_count,
        const void* opaque_argument_5,
        std::uint8_t opaque_argument_6,
        const void* opaque_argument_7) {
        Impl* self{};
        TargetFunction original{};
        HookManager::CallbackLease lease;
        {
            std::scoped_lock process_lock(process_mutex_);
            self = active_.load(std::memory_order_acquire);
            if (self != nullptr) {
                lease = self->hooks_->AcquireCallback(self->hook_id_);
                if (lease) original = self->original_;
                else self = nullptr;
            }
            if (self == nullptr) original = passthrough_.load(std::memory_order_acquire);
        }
        if (original == nullptr) return result;

        auto* const returned_result = original(
            handler, result, input_data, input_bit_count, opaque_argument_5,
            opaque_argument_6, opaque_argument_7);
        // The caller-owned sret object is only read before this detour returns.
        // Packet bytes are never dereferenced, copied, hashed, or emitted.
        if (lease) self->Record(input_data, input_bit_count, result, returned_result);
        return returned_result;
    }

    std::shared_ptr<HookManager> hooks_;
    std::string owner_;
    std::string label_;
    std::uint64_t hook_id_{};
    TargetFunction original_{};
    std::atomic_bool started_{};
    bool owner_registered_{};
    std::atomic<std::uint64_t> call_count_{};
    std::atomic<std::uint64_t> successful_result_count_{};
    std::atomic<std::uint64_t> error_result_count_{};
    std::atomic<std::uint64_t> input_nonzero_bit_count_call_count_{};
    std::atomic<std::uint64_t> output_nonzero_bit_count_call_count_{};
    std::atomic<std::uint64_t> null_input_data_count_{};
    std::atomic<std::uint64_t> null_output_data_count_{};
    std::atomic<std::uint64_t> same_data_pointer_result_count_{};
    std::atomic<std::uint64_t> invalid_input_argument_count_{};
    std::atomic<std::uint64_t> invalid_output_result_count_{};
    std::atomic<std::uint64_t> result_pointer_mismatch_count_{};
    std::atomic<std::uint64_t> unexpected_error_value_count_{};
    std::atomic<std::uint64_t> aggregate_overflow_count_{};
    std::atomic<std::uint32_t> maximum_input_bit_count_{};
    std::atomic<std::uint32_t> maximum_output_bit_count_{};
    std::atomic<std::uint64_t> input_ceil_byte_total_{};
    std::atomic<std::uint64_t> output_ceil_byte_total_{};
    std::mutex stop_mutex_;
    static std::atomic<Impl*> active_;
    static std::atomic<TargetFunction> passthrough_;
    static std::mutex process_mutex_;
};

std::atomic<UeOutboundBitCountProbe::Impl*> UeOutboundBitCountProbe::Impl::active_{};
std::atomic<UeOutboundBitCountProbe::TargetFunction> UeOutboundBitCountProbe::Impl::passthrough_{};
std::mutex UeOutboundBitCountProbe::Impl::process_mutex_;

UeOutboundBitCountProbe::UeOutboundBitCountProbe(
    std::unique_ptr<HookBackend> backend, const UeGenerationTraits& traits)
    : impl_(std::make_unique<Impl>(std::make_shared<HookManager>(std::move(backend)), traits)) {}

UeOutboundBitCountProbe::UeOutboundBitCountProbe(
    std::shared_ptr<HookManager> hooks, const UeGenerationTraits& traits)
    : impl_(std::make_unique<Impl>(std::move(hooks), traits)) {}

UeOutboundBitCountProbe::~UeOutboundBitCountProbe() {
    if (impl_ != nullptr && !impl_->Stop(std::chrono::milliseconds::zero())) {
        // The detour is disabled and detached from active_, but an in-flight
        // target still owns the HookManager lease. Keep this generation mapped.
        static_cast<void>(impl_.release());
    }
}

bool UeOutboundBitCountProbe::Start(void* target) { return impl_->Start(target); }

bool UeOutboundBitCountProbe::Stop(std::chrono::milliseconds timeout) noexcept {
    return impl_->Stop(timeout);
}

bool UeOutboundBitCountProbe::Started() const noexcept { return impl_->Started(); }

UeOutboundBitCountProbeSnapshot UeOutboundBitCountProbe::Snapshot() const noexcept {
    return impl_->Snapshot();
}

}  // namespace ue
ABC_NAMESPACE_END
