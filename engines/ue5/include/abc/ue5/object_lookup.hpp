#pragma once
#include <abc/ue/object_lookup.hpp>
#include <abc/ue5/symbol_resolver.hpp>
#include <abc/ue5/engine_policy.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5 {
inline constexpr std::string_view kUe5ObjectFindFeature = ue::kUe5Traits.object_find_feature;
inline constexpr std::string_view kUe5StaticFindObjectSymbol = ue::kUe5Traits.static_find_object_symbol;
inline constexpr std::string_view kUe5StaticFindObjectAbiValidator = ue::kUe5Traits.static_find_object_validator;

using Ue5ObjectLookup = ue::UeObjectLookup;

inline void RegisterUe5ObjectLookupValidator(
    FeatureLayoutValidatorRegistry& validators, const Ue5EnginePolicy& policy) {
    ue::RegisterUeObjectLookupValidator(validators, policy, ue::kUe5Traits);
}

[[nodiscard]] inline Ue5ObjectLookup CreateUe5ObjectLookup(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const Ue5EnginePolicy& policy) {
    return ue::CreateUeObjectLookup(profile, resolution, memory, policy, ue::kUe5Traits);
}
}  // namespace ue5
ABC_NAMESPACE_END
