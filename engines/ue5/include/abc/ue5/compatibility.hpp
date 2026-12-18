#pragma once

#include <abc/engine_compatibility.hpp>
#include <abc/ue5/build_profile.hpp>
#include <abc/ue5/symbol_resolver.hpp>

#include <optional>
#include <span>

ABC_NAMESPACE_BEGIN
namespace ue5 {

[[nodiscard]] EngineCompatibilitySnapshot BuildCompatibilitySnapshot(
    std::optional<BuildFingerprint>, std::optional<BuildProfile>,
    std::optional<ProfileResolutionSnapshot>, std::vector<AvailableServiceVersion>,
    std::span<const std::string_view> required_features);
void NormalizeCompatibilitySnapshot(EngineCompatibilitySnapshot&,
    std::span<const std::string_view> required_features) noexcept;

} // namespace ue5
ABC_NAMESPACE_END
