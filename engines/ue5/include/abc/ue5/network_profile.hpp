#pragma once
#include <abc/ue/network_profile.hpp>
#include <abc/ue5/symbol_resolver.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5 {
using ActivatedUe5PacketCaptureBoundary = ue::ActivatedUePacketCaptureBoundary;
using ActivatedUe5PacketProtocol = ue::ActivatedUePacketProtocol;
inline ActivatedUe5PacketProtocol ActivateUe5PacketProtocol(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution) {
    return ue::ActivateUePacketProtocol(profile, resolution);
}
}  // namespace ue5
ABC_NAMESPACE_END
