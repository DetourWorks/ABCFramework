#pragma once

#include <abc/plugin_compatibility.hpp>

#include <filesystem>

ABC_NAMESPACE_BEGIN

class PluginCatalogSnapshot;

namespace detail {

// Compatibility checks are synchronous. Borrow both inventories for the
// duration of the call, including when the host supplies its own policy.
struct PluginCompatibilityView {
    std::uint32_t api_major;
    std::uint32_t api_minor;
    const std::optional<std::string>& game_id;
    const std::optional<std::string>& build_id;
    const std::vector<AvailablePluginVersion>& plugins;
    const std::vector<AvailableServiceVersion>& services;
    const PluginLoadPolicy& load_policy;

    PluginCompatibilityView(const auto& context, const PluginLoadPolicy& policy) noexcept
        : api_major(context.api_major), api_minor(context.api_minor),
          game_id(context.game_id), build_id(context.build_id), plugins(context.plugins),
          services(context.services), load_policy(policy) {}
};

[[nodiscard]] PluginCompatibilityResult EvaluateCompatibilityView(
    const PluginManifest& manifest, const PluginCompatibilityView& context);
[[nodiscard]] PluginCatalogSnapshot DiscoverCompatibleCatalog(
    const std::filesystem::path& plugin_root, const PluginCompatibilityView& context);

}  // namespace detail
ABC_NAMESPACE_END
