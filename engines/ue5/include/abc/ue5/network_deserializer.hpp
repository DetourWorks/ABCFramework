#pragma once
#include <abc/ue/network_deserializer.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5 {
using Ue5AckMode = ue::UeAckMode;
using Ue5Bunch = ue::UeBunch;
using Ue5BunchLayout = ue::UeBunchLayout;
using Ue5ChannelSchema = ue::UeChannelSchema;
using Ue5DecodedField = ue::UeDecodedField;
using Ue5FieldDefinition = ue::UeFieldDefinition;
using Ue5FieldEncoding = ue::UeFieldEncoding;
using Ue5FieldStreamEncoding = ue::UeFieldStreamEncoding;
using Ue5FieldValue = ue::UeFieldValue;
using Ue5NetworkDeserializer = ue::UeNetworkDeserializer;
using Ue5PacketCaptureStage = ue::UePacketCaptureStage;
using Ue5PacketDeserializeResult = ue::UePacketDeserializeResult;
using Ue5PacketDeserializeStatus = ue::UePacketDeserializeStatus;
using Ue5PacketDirection = ue::UePacketDirection;
using Ue5PacketHeader = ue::UePacketHeader;
using Ue5PacketHeaderLayout = ue::UePacketHeaderLayout;
using Ue5PacketInput = ue::UePacketInput;
using Ue5PacketLimits = ue::UePacketLimits;
using Ue5PacketProtection = ue::UePacketProtection;
using Ue5PacketProtocolProfile = ue::UePacketProtocolProfile;
using Ue5PartialIdMode = ue::UePartialIdMode;
using Ue5SchemaFamily = ue::UeSchemaFamily;
using Ue5Vector3f = ue::UeVector3f;
[[nodiscard]] inline std::optional<std::string> ValidateUe5PacketProtocolProfile(
    const Ue5PacketProtocolProfile& profile) {
    return ue::ValidateUePacketProtocolProfile(profile);
}
}  // namespace ue5
ABC_NAMESPACE_END
