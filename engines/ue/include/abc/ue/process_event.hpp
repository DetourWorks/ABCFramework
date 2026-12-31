#pragma once
#include <abc/brand_config.hpp>

#include <abc/ue/symbol_resolver.hpp>
#include <abc/ue/engine_policy.hpp>
#include <abc/ue/traits.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace ue {

inline constexpr std::string_view kUeProcessEventFeature = "ue5.process-event";
inline constexpr std::string_view kUeProcessEventSymbol = "ue5.ProcessEvent";
inline constexpr std::string_view kUeProcessEventAbiValidator =
    "ue5-process-event-abi-v1";
inline constexpr std::string_view kUeActorProcessEventFeature =
    "ue5.actor-process-event";
inline constexpr std::string_view kUeActorProcessEventSymbol =
    "ue5.AActorProcessEvent";
inline constexpr std::string_view kUeActorProcessEventAbiValidator =
    "ue5-actor-process-event-abi-v1";

using UeProcessEventInvoker = std::function<bool(
    std::uintptr_t object,
    std::uintptr_t function,
    void* parameters,
    std::size_t parameter_size)>;

[[nodiscard]] FeatureLayoutValidatorRegistry UeFeatureLayoutValidators(
    const UeEnginePolicy& policy, const UeGenerationTraits& traits = kUe5Traits);
void RegisterUeFeatureLayoutValidators(
    FeatureLayoutValidatorRegistry& validators, const UeEnginePolicy& policy,
    const UeGenerationTraits& traits = kUe5Traits);
[[nodiscard]] UeProcessEventInvoker CreateUeProcessEventInvoker(
    const BuildProfile& profile,
    const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const UeEnginePolicy& policy,
    const UeGenerationTraits& traits = kUe5Traits);

}  // namespace ue
ABC_NAMESPACE_END
