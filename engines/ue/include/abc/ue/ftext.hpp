#pragma once
#include <abc/brand_config.hpp>

#include <abc/ue/symbol_resolver.hpp>
#include <abc/ue/engine_policy.hpp>
#include <abc/ue/traits.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace ue {

inline constexpr std::string_view kUeFTextFeature = "ue5.ftext";
inline constexpr std::string_view kUeFTextValidator = "ue5-ftext-layout-v1";
inline constexpr std::string_view kUeFTextDisplayGetter = "ue5.FTextData.GetDisplayString";
inline constexpr std::string_view kUeFTextTableGetter =
    "ue5.FTextDataStringTableEntry.GetSharedDisplayString";
inline constexpr std::string_view kUeStringTableRegistry = "ue5.StringTableRegistry";

void RegisterUeFTextValidator(
    FeatureLayoutValidatorRegistry& validators, const UeEnginePolicy& policy,
    const UeGenerationTraits& traits = kUe5Traits);

// Copies an existing display/source string. Never calls UE or retains its pointers.
[[nodiscard]] std::string ReadUeFTextUtf8(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const std::array<std::uint8_t, 16>& text, UeFTextReadPolicy policy,
    const UeGenerationTraits& traits = kUe5Traits) noexcept;

[[nodiscard]] std::string ReadUeFTextUtf8(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, std::uintptr_t address, UeFTextReadPolicy policy,
    const UeGenerationTraits& traits = kUe5Traits) noexcept;

}  // namespace ue
ABC_NAMESPACE_END
