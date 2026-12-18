#pragma once
#include <abc/brand_config.hpp>

#include <abc/ue5/symbol_resolver.hpp>
#include <abc/ue5/engine_policy.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace ue5 {

inline constexpr std::string_view kUe5ProcessEventFeature = "ue5.process-event";
inline constexpr std::string_view kUe5ProcessEventSymbol = "ue5.ProcessEvent";
inline constexpr std::string_view kUe5ProcessEventAbiValidator =
    "ue5-process-event-abi-v1";
inline constexpr std::string_view kUe5ActorProcessEventFeature =
    "ue5.actor-process-event";
inline constexpr std::string_view kUe5ActorProcessEventSymbol =
    "ue5.AActorProcessEvent";
inline constexpr std::string_view kUe5ActorProcessEventAbiValidator =
    "ue5-actor-process-event-abi-v1";

using Ue5ProcessEventInvoker = std::function<bool(
    std::uintptr_t object,
    std::uintptr_t function,
    void* parameters,
    std::size_t parameter_size)>;

[[nodiscard]] FeatureLayoutValidatorRegistry Ue5FeatureLayoutValidators(const Ue5EnginePolicy& policy);
void RegisterUe5FeatureLayoutValidators(FeatureLayoutValidatorRegistry& validators, const Ue5EnginePolicy& policy);
[[nodiscard]] Ue5ProcessEventInvoker CreateUe5ProcessEventInvoker(
    const BuildProfile& profile,
    const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const Ue5EnginePolicy& policy);

}  // namespace ue5
ABC_NAMESPACE_END
