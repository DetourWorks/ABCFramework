#pragma once
#include <abc/ue/ftext.hpp>
#include <abc/ue4/symbol_resolver.hpp>
#include <abc/ue4/engine_policy.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
inline constexpr std::string_view kUe4FTextFeature = ue::kUe4Traits.ftext_feature;
inline constexpr std::string_view kUe4FTextValidator = ue::kUe4Traits.ftext_validator;
inline constexpr std::string_view kUe4FTextDisplayGetter = ue::kUe4Traits.ftext_display_getter_symbol;
inline constexpr std::string_view kUe4FTextTableGetter = ue::kUe4Traits.ftext_table_getter_symbol;
inline constexpr std::string_view kUe4StringTableRegistry = ue::kUe4Traits.string_table_registry_symbol;

inline void RegisterUe4FTextValidator(FeatureLayoutValidatorRegistry& validators, const Ue4EnginePolicy& policy) {
    ue::RegisterUeFTextValidator(validators, policy, ue::kUe4Traits);
}

[[nodiscard]] inline std::string ReadUe4FTextUtf8(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const std::array<std::uint8_t, 16>& text, Ue4FTextReadPolicy policy) noexcept {
    return ue::ReadUeFTextUtf8(profile, resolution, memory, text, policy, ue::kUe4Traits);
}

[[nodiscard]] inline std::string ReadUe4FTextUtf8(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, std::uintptr_t address, Ue4FTextReadPolicy policy) noexcept {
    return ue::ReadUeFTextUtf8(profile, resolution, memory, address, policy, ue::kUe4Traits);
}
}  // namespace ue4
ABC_NAMESPACE_END
