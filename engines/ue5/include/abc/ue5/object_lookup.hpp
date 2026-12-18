#pragma once
#include <abc/brand_config.hpp>

#include <abc/ue5/symbol_resolver.hpp>
#include <abc/ue5/engine_policy.hpp>

#include <cstdint>
#include <functional>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace ue5 {

inline constexpr std::string_view kUe5ObjectFindFeature = "ue5.object-find";
inline constexpr std::string_view kUe5StaticFindObjectSymbol = "ue5.StaticFindObject";
inline constexpr std::string_view kUe5StaticFindObjectAbiValidator =
    "ue5-static-find-object-abi-v1";

using Ue5ObjectLookup = std::function<std::uintptr_t(const wchar_t* full_path)>;

void RegisterUe5ObjectLookupValidator(FeatureLayoutValidatorRegistry& validators, const Ue5EnginePolicy& policy);
[[nodiscard]] Ue5ObjectLookup CreateUe5ObjectLookup(
    const BuildProfile& profile,
    const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const Ue5EnginePolicy& policy);

}  // namespace ue5
ABC_NAMESPACE_END
