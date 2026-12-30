#pragma once
#include <abc/ue/process_event.hpp>
#include <abc/ue4/symbol_resolver.hpp>
#include <abc/ue4/engine_policy.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
inline constexpr std::string_view kUe4ProcessEventFeature = ue::kUe4Traits.process_event_feature;
inline constexpr std::string_view kUe4ProcessEventSymbol = ue::kUe4Traits.process_event_symbol;
inline constexpr std::string_view kUe4ProcessEventAbiValidator = ue::kUe4Traits.process_event_validator;
inline constexpr std::string_view kUe4ActorProcessEventFeature = ue::kUe4Traits.actor_process_event_feature;
inline constexpr std::string_view kUe4ActorProcessEventSymbol = ue::kUe4Traits.actor_process_event_symbol;
inline constexpr std::string_view kUe4ActorProcessEventAbiValidator = ue::kUe4Traits.actor_process_event_validator;

using Ue4ProcessEventInvoker = ue::UeProcessEventInvoker;

inline void RegisterUe4FeatureLayoutValidators(
    FeatureLayoutValidatorRegistry& validators, const Ue4EnginePolicy& policy) {
    ue::RegisterUeFeatureLayoutValidators(validators, policy, ue::kUe4Traits);
}

[[nodiscard]] inline FeatureLayoutValidatorRegistry Ue4FeatureLayoutValidators(const Ue4EnginePolicy& policy) {
    return ue::UeFeatureLayoutValidators(policy, ue::kUe4Traits);
}

[[nodiscard]] inline Ue4ProcessEventInvoker CreateUe4ProcessEventInvoker(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const Ue4EnginePolicy& policy) {
    return ue::CreateUeProcessEventInvoker(profile, resolution, memory, policy, ue::kUe4Traits);
}
}  // namespace ue4
ABC_NAMESPACE_END
