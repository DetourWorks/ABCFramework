#pragma once

#include <abc/brand_config.hpp>

#include "abc/plugin_compatibility.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

ABC_NAMESPACE_BEGIN

enum class PluginCatalogStatus : std::uint8_t {
    Valid,
    InvalidManifest,
    InvalidPackage,
    DuplicateId,
    Incompatible,
};

struct PluginCatalogIssue {
    std::string code;
    std::string path;
    std::string message;
};

struct PluginCatalogEntry {
    std::filesystem::path package_root;
    std::filesystem::path manifest_file;
    std::filesystem::path entry_file;
    std::optional<PluginManifest> manifest;
    PluginCatalogStatus status{PluginCatalogStatus::InvalidManifest};
    std::vector<PluginCatalogIssue> issues;
    std::optional<PluginCompatibilityResult> compatibility;
    // Exact input of the dependency plan. Staging checks the private copy
    // before publication, including when timestamps and file sizes match.
    std::string manifest_bytes;

    [[nodiscard]] bool MatchesManifestFile(const std::filesystem::path& file) const;

    [[nodiscard]] std::string_view Id() const noexcept {
        return manifest ? std::string_view(manifest->id) : std::string_view{};
    }
    [[nodiscard]] bool LoadCandidate() const noexcept {
        return status == PluginCatalogStatus::Valid;
    }
};

namespace detail {
struct PluginIdHash final {
    using is_transparent = void;
    std::size_t operator()(std::string_view id) const noexcept {
        return std::hash<std::string_view>{}(id);
    }
};
using PluginIdIndex = std::unordered_map<std::string, std::size_t, PluginIdHash, std::equal_to<>>;
}  // namespace detail

class PluginCatalogSnapshot final {
public:
    explicit PluginCatalogSnapshot(std::vector<PluginCatalogEntry> entries = {});

    [[nodiscard]] const std::vector<PluginCatalogEntry>& Entries() const noexcept {
        return entries_;
    }
    [[nodiscard]] const PluginCatalogEntry* Find(std::string_view id) const noexcept;
    [[nodiscard]] std::vector<AvailablePluginVersion> AvailablePlugins() const;

private:
    std::vector<PluginCatalogEntry> entries_;
    detail::PluginIdIndex index_;
};

// One reader per lifecycle or catalog worker. Reuse only validated JSON
// whose bytes are unchanged since that reader's last directory scan.
class PluginCatalogReader final {
public:
    [[nodiscard]] PluginCatalogSnapshot Read(
        const std::filesystem::path& plugin_root, const PluginLoadPolicy& load_policy = {});

private:
    std::unordered_map<std::string, PluginManifest> manifests_;
};

[[nodiscard]] PluginCatalogSnapshot DiscoverPluginCatalog(
    const std::filesystem::path& plugin_root,
    const std::optional<PluginCompatibilityContext>& compatibility = std::nullopt,
    const PluginLoadPolicy& load_policy = {});

ABC_NAMESPACE_END
