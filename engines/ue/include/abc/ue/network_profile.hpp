#pragma once
#include <abc/brand_config.hpp>

#include <abc/ue/build_profile.hpp>
#include <abc/ue/symbol_resolver.hpp>

#include <cstdint>
#include <optional>
#include <string>

ABC_NAMESPACE_BEGIN
namespace ue {

// A resolved boundary is valid only for the BuildProfile and resolver snapshot
// supplied to ActivateUePacketProtocol.
struct ActivatedUePacketCaptureBoundary final {
    UePacketDirection direction{UePacketDirection::Unknown};
    std::string feature;
    std::string abi_validator;
    std::string symbol;
    std::uintptr_t address{};
    UePacketCaptureStage stage{UePacketCaptureStage::Unknown};
    UePacketProtection protection{UePacketProtection::Unknown};
};

struct ActivatedUePacketProtocol final {
    UePacketProtocolProfile protocol;
    ActivatedUePacketCaptureBoundary inbound;
    ActivatedUePacketCaptureBoundary outbound;
};

// Activates a packet decoder declaration only when both directions are backed
// by the same validated resolver snapshot. Parsing a profile never enables
// packet decoding on its own.
[[nodiscard]] std::optional<ActivatedUePacketProtocol> ActivateUePacketProtocol(
    const BuildProfile& profile,
    const ProfileResolutionSnapshot& resolution,
    std::string* error = nullptr);

}  // namespace ue
ABC_NAMESPACE_END
