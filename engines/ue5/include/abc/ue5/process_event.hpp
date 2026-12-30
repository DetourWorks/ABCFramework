#pragma once
#include <abc/ue/process_event.hpp>
#include <abc/ue5/symbol_resolver.hpp>
#include <abc/ue5/engine_policy.hpp>
#if defined(ABC_UE5_HAS_MODS) && ABC_UE5_HAS_MODS
#include <abc/ue5/pak.hpp>
#endif

ABC_NAMESPACE_BEGIN
namespace ue5 {
inline constexpr std::string_view kUe5ProcessEventFeature = ue::kUe5Traits.process_event_feature;
inline constexpr std::string_view kUe5ProcessEventSymbol = ue::kUe5Traits.process_event_symbol;
inline constexpr std::string_view kUe5ProcessEventAbiValidator = ue::kUe5Traits.process_event_validator;
inline constexpr std::string_view kUe5ActorProcessEventFeature = ue::kUe5Traits.actor_process_event_feature;
inline constexpr std::string_view kUe5ActorProcessEventSymbol = ue::kUe5Traits.actor_process_event_symbol;
inline constexpr std::string_view kUe5ActorProcessEventAbiValidator = ue::kUe5Traits.actor_process_event_validator;

using Ue5ProcessEventInvoker = ue::UeProcessEventInvoker;

inline void RegisterUe5FeatureLayoutValidators(
    FeatureLayoutValidatorRegistry& validators, const Ue5EnginePolicy& policy) {
    ue::RegisterUeFeatureLayoutValidators(validators, policy, ue::kUe5Traits);
#if defined(ABC_UE5_HAS_MODS) && ABC_UE5_HAS_MODS
    RegisterUe5PakValidator(validators);
#endif
}

[[nodiscard]] inline FeatureLayoutValidatorRegistry Ue5FeatureLayoutValidators(const Ue5EnginePolicy& policy) {
    FeatureLayoutValidatorRegistry validators;
    RegisterUe5FeatureLayoutValidators(validators, policy);
    return validators;
}

[[nodiscard]] inline Ue5ProcessEventInvoker CreateUe5ProcessEventInvoker(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const Ue5EnginePolicy& policy) {
    return ue::CreateUeProcessEventInvoker(profile, resolution, memory, policy, ue::kUe5Traits);
}
}  // namespace ue5
ABC_NAMESPACE_END
