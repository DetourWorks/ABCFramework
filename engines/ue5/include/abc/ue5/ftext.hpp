#pragma once
#include <abc/ue/ftext.hpp>
#include <abc/ue5/symbol_resolver.hpp>
#include <abc/ue5/engine_policy.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5 {
inline constexpr std::string_view kUe5FTextFeature = ue::kUe5Traits.ftext_feature;
inline constexpr std::string_view kUe5FTextValidator = ue::kUe5Traits.ftext_validator;
inline constexpr std::string_view kUe5FTextDisplayGetter = ue::kUe5Traits.ftext_display_getter_symbol;
inline constexpr std::string_view kUe5FTextTableGetter = ue::kUe5Traits.ftext_table_getter_symbol;
inline constexpr std::string_view kUe5StringTableRegistry = ue::kUe5Traits.string_table_registry_symbol;

inline void RegisterUe5FTextValidator(FeatureLayoutValidatorRegistry& validators, const Ue5EnginePolicy& policy) {
    ue::RegisterUeFTextValidator(validators, policy, ue::kUe5Traits);
}

[[nodiscard]] inline std::string ReadUe5FTextUtf8(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const std::array<std::uint8_t, 16>& text, Ue5FTextReadPolicy policy) noexcept {
    return ue::ReadUeFTextUtf8(profile, resolution, memory, text, policy, ue::kUe5Traits);
}

[[nodiscard]] inline std::string ReadUe5FTextUtf8(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, std::uintptr_t address, Ue5FTextReadPolicy policy) noexcept {
    return ue::ReadUeFTextUtf8(profile, resolution, memory, address, policy, ue::kUe5Traits);
}
}  // namespace ue5
ABC_NAMESPACE_END
