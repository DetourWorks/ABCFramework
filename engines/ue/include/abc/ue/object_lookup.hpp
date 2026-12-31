#pragma once
#include <abc/brand_config.hpp>

#include <abc/ue/symbol_resolver.hpp>
#include <abc/ue/engine_policy.hpp>
#include <abc/ue/traits.hpp>

#include <cstdint>
#include <functional>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace ue {

inline constexpr std::string_view kUeObjectFindFeature = "ue5.object-find";
inline constexpr std::string_view kUeStaticFindObjectSymbol = "ue5.StaticFindObject";
inline constexpr std::string_view kUeStaticFindObjectAbiValidator =
    "ue5-static-find-object-abi-v1";

using UeObjectLookup = std::function<std::uintptr_t(const wchar_t* full_path)>;

void RegisterUeObjectLookupValidator(
    FeatureLayoutValidatorRegistry& validators, const UeEnginePolicy& policy,
    const UeGenerationTraits& traits = kUe5Traits);
[[nodiscard]] UeObjectLookup CreateUeObjectLookup(
    const BuildProfile& profile,
    const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const UeEnginePolicy& policy,
    const UeGenerationTraits& traits = kUe5Traits);

}  // namespace ue
ABC_NAMESPACE_END
