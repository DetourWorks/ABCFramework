#pragma once
#include <abc/ue/object_lookup.hpp>
#include <abc/ue4/symbol_resolver.hpp>
#include <abc/ue4/engine_policy.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
inline constexpr std::string_view kUe4ObjectFindFeature = ue::kUe4Traits.object_find_feature;
inline constexpr std::string_view kUe4StaticFindObjectSymbol = ue::kUe4Traits.static_find_object_symbol;
inline constexpr std::string_view kUe4StaticFindObjectAbiValidator = ue::kUe4Traits.static_find_object_validator;

using Ue4ObjectLookup = ue::UeObjectLookup;

inline void RegisterUe4ObjectLookupValidator(
    FeatureLayoutValidatorRegistry& validators, const Ue4EnginePolicy& policy) {
    ue::RegisterUeObjectLookupValidator(validators, policy, ue::kUe4Traits);
}

[[nodiscard]] inline Ue4ObjectLookup CreateUe4ObjectLookup(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const Ue4EnginePolicy& policy) {
    return ue::CreateUeObjectLookup(profile, resolution, memory, policy, ue::kUe4Traits);
}
}  // namespace ue4
ABC_NAMESPACE_END
