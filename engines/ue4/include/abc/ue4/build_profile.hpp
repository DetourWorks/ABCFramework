#pragma once
#include <abc/ue/build_profile.hpp>
#include <abc/ue4/network_deserializer.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
using ue::BuildFingerprint;
using ue::BuildProfile;
using ue::BuildProfileCatalog;
using ue::BuildProfileCatalogLayer;
using ue::BuildProfileCatalogSnapshot;
using ue::BuildProfileParseResult;
using ue::BuildProfileSchemaJson;
using ue::FingerprintPeFile;
using ue::kBuildProfileSchemaVersion;
using ue::kMaximumBuildProfileBytes;
using ue::LoadBuildProfile;
using ue::ParseBuildProfile;
using ue::ProfileDiagnostic;
using ue::ProfileLayoutCandidate;
using ue::ProfileNetworkCaptureBoundary;
using ue::ProfileNetworkProtocol;
using ue::ProfileResolveKind;
using ue::ProfileResolveRule;
using ue::ProfileSymbol;
}  // namespace ue4
ABC_NAMESPACE_END
