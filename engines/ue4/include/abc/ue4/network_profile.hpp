#pragma once
#include <abc/ue/network_profile.hpp>
#include <abc/ue4/symbol_resolver.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
using ActivatedUe4PacketCaptureBoundary = ue::ActivatedUePacketCaptureBoundary;
using ActivatedUe4PacketProtocol = ue::ActivatedUePacketProtocol;
inline ActivatedUe4PacketProtocol ActivateUe4PacketProtocol(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution) {
    return ue::ActivateUePacketProtocol(profile, resolution);
}
}  // namespace ue4
ABC_NAMESPACE_END
