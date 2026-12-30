#pragma once
#include <abc/brand_config.hpp>

#include <abc/hook_manager.hpp>
#include <abc/ue/traits.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>

ABC_NAMESPACE_BEGIN
namespace ue {

// This is the exact, transient ABI result storage used by the verified
// PacketHandler outgoing transform. The probe never retains or dereferences
// data; it only reads the scalar fields while the caller-owned result is live.
struct UePacketHandlerOutgoingTransformResult final {
    const void* data{};
    std::int32_t bit_count{};
    std::uint8_t error{};
    std::uint8_t padding[3]{};
};

static_assert(sizeof(UePacketHandlerOutgoingTransformResult) == 16U);
static_assert(offsetof(UePacketHandlerOutgoingTransformResult, data) == 0U);
static_assert(offsetof(UePacketHandlerOutgoingTransformResult, bit_count) == 8U);
static_assert(offsetof(UePacketHandlerOutgoingTransformResult, error) == 12U);

// Metadata only. This deliberately contains neither packet bytes nor any
// process address captured from a hooked invocation.
struct UeOutboundBitCountProbeSnapshot final {
    bool started{};
    std::uint64_t call_count{};
    std::uint64_t successful_result_count{};
    std::uint64_t error_result_count{};
    std::uint64_t input_nonzero_bit_count_call_count{};
    std::uint64_t output_nonzero_bit_count_call_count{};
    std::uint64_t null_input_data_count{};
    std::uint64_t null_output_data_count{};
    std::uint64_t same_data_pointer_result_count{};
    std::uint64_t invalid_input_argument_count{};
    std::uint64_t invalid_output_result_count{};
    std::uint64_t result_pointer_mismatch_count{};
    std::uint64_t unexpected_error_value_count{};
    // Number of invocations for which one or more aggregate counters had to
    // saturate. The overflow counter itself also saturates silently.
    std::uint64_t aggregate_overflow_count{};
    std::uint32_t maximum_input_bit_count{};
    std::uint32_t maximum_output_bit_count{};
    std::uint64_t input_ceil_byte_total{};
    std::uint64_t output_ceil_byte_total{};
};

class UeOutboundBitCountProbe final {
public:
    // This raw declaration intentionally mirrors the machine ABI rather than
    // relying on compiler-specific aggregate-return lowering. It preserves
    // RCX/RDX/R8/R9 and the three verified stack arguments exactly.
    using TargetFunction = UePacketHandlerOutgoingTransformResult* (__fastcall*)(
        void* handler,
        UePacketHandlerOutgoingTransformResult* result,
        const void* input_data,
        std::int32_t input_bit_count,
        const void* opaque_argument_5,
        std::uint8_t opaque_argument_6,
        const void* opaque_argument_7);

    explicit UeOutboundBitCountProbe(
        std::unique_ptr<HookBackend> backend,
        const UeGenerationTraits& traits = kUe5Traits);
    explicit UeOutboundBitCountProbe(
        std::shared_ptr<HookManager> hooks,
        const UeGenerationTraits& traits = kUe5Traits);
    ~UeOutboundBitCountProbe();

    UeOutboundBitCountProbe(const UeOutboundBitCountProbe&) = delete;
    UeOutboundBitCountProbe& operator=(const UeOutboundBitCountProbe&) = delete;

    [[nodiscard]] bool Start(void* target);
    // Disables new detour entries, then drains callbacks within timeout. A
    // false result leaves the disabled generation intact for quarantine and
    // may be retried after its in-flight target invocation returns.
    bool Stop(
        std::chrono::milliseconds timeout = std::chrono::seconds(5)) noexcept;
    [[nodiscard]] bool Started() const noexcept;
    [[nodiscard]] UeOutboundBitCountProbeSnapshot Snapshot() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ue
ABC_NAMESPACE_END
