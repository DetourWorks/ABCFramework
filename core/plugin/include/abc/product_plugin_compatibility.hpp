#pragma once

#include <abc/plugin_compatibility_view.hpp>

ABC_NAMESPACE_BEGIN

// Keep the product namespace associated with the context (including inside
// std::optional) so unqualified calls find the product's policy entry points.
template<class ProductTag>
struct ProductPluginCompatibilityContext {
    std::uint32_t api_major{};
    std::uint32_t api_minor{};
    // Both values come from the same validated Build Fingerprint snapshot.
    std::optional<std::string> game_id;
    std::optional<std::string> build_id;
    // Must contain unique IDs; invalid snapshots are rejected before evaluation.
    std::vector<AvailablePluginVersion> plugins;
    // Must contain unique Ready/Degraded services exposed by the service view.
    std::vector<AvailableServiceVersion> services;
    PluginLoadPolicy load_policy;

    [[nodiscard]] PluginCompatibilityContext ForHost(const PluginLoadPolicy& policy) const {
        return {api_major, api_minor, game_id, build_id, plugins, services, policy};
    }
};

ABC_NAMESPACE_END
