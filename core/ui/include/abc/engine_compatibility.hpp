#pragma once
#include <abc/brand_config.hpp>
#include <abc/plugin_compatibility.hpp>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN

enum class CompatibilityLevel : std::uint8_t { Unknown, CoreOnly, Partial, Supported };
struct EngineFeatureSnapshot {
    std::string id;
    bool available{};
    bool validated{};
    std::string reason;
    bool attempted{true};
};
struct EngineCompatibilitySnapshot {
    std::string game_id;
    std::string build_id;
    std::string profile_source;
    std::string profile_hash;
    CompatibilityLevel level{CompatibilityLevel::Unknown};
    std::string reason;
    std::vector<EngineFeatureSnapshot> features;
    std::vector<AvailableServiceVersion> services;
    // Immutable product-owned detail; only the publishing page provider reads it.
    std::shared_ptr<const void> page_data;
    void NormalizeLevel() noexcept;
    [[nodiscard]] const EngineFeatureSnapshot* FindFeature(std::string_view id) const noexcept;
};
ABC_NAMESPACE_END
