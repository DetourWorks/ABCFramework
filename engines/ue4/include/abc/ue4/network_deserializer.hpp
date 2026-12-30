#pragma once
#include <abc/ue/network_deserializer.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
using Ue4AckMode = ue::UeAckMode;
using Ue4Bunch = ue::UeBunch;
using Ue4BunchLayout = ue::UeBunchLayout;
using Ue4ChannelSchema = ue::UeChannelSchema;
using Ue4DecodedField = ue::UeDecodedField;
using Ue4FieldDefinition = ue::UeFieldDefinition;
using Ue4FieldEncoding = ue::UeFieldEncoding;
using Ue4FieldStreamEncoding = ue::UeFieldStreamEncoding;
using Ue4FieldValue = ue::UeFieldValue;
using Ue4NetworkDeserializer = ue::UeNetworkDeserializer;
using Ue4PacketCaptureStage = ue::UePacketCaptureStage;
using Ue4PacketDeserializeResult = ue::UePacketDeserializeResult;
using Ue4PacketDeserializeStatus = ue::UePacketDeserializeStatus;
using Ue4PacketDirection = ue::UePacketDirection;
using Ue4PacketHeader = ue::UePacketHeader;
using Ue4PacketHeaderLayout = ue::UePacketHeaderLayout;
using Ue4PacketInput = ue::UePacketInput;
using Ue4PacketLimits = ue::UePacketLimits;
using Ue4PacketProtection = ue::UePacketProtection;
using Ue4PacketProtocolProfile = ue::UePacketProtocolProfile;
using Ue4PartialIdMode = ue::UePartialIdMode;
using Ue4SchemaFamily = ue::UeSchemaFamily;
using Ue4Vector3f = ue::UeVector3f;
[[nodiscard]] inline std::optional<std::string> ValidateUe4PacketProtocolProfile(
    const Ue4PacketProtocolProfile& profile) {
    return ue::ValidateUePacketProtocolProfile(profile);
}
}  // namespace ue4
ABC_NAMESPACE_END
