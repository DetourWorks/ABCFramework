#pragma once
#include <abc/brand_config.hpp>
#include <abc/ue5/mod_container.hpp>
#include <abc/ue5/mod_group_names.hpp>
#include <abc/ue5/pak_mod_layout.hpp>
#include <abc/directory_change_monitor.hpp>
#include <abc/ue5/pak_mod_settings.hpp>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue5 {
struct PakModGroupName {
    std::string_view group;
    std::string_view skin;
};
PakModGroupName ParsePakModGroup(std::string_view token);

struct PakModCatalogEntry {
    std::string key, name;
    std::string parent_folder; // Relative to ~mods, with the folder's original spelling.
    std::set<std::string> assets, vehicles, model_vehicles;
    // Classified group tokens, see PakModGroupName. A mod that replaces two outfits of one
    // character carries both skins of that character, never a token per pair of them.
    std::set<std::string> resource_groups;
    // Index-only content fingerprints. Empty means unknown or inconsistent across containers.
    // IoStore chunk keys are raw 12-byte IDs, independent of directory mount-point spelling.
    std::map<std::string, std::string> asset_fingerprints, chunk_fingerprints;
    // Keep restricted rows internally so every container of a multi-pak mod is refused together.
    // User-facing enumerations omit them; forceLoad only overrides conflicts.
    bool enabled{}, disabled_files{}, index_complete{true}, restricted{}, hot_only{};
    std::vector<std::filesystem::path> containers;
    std::string analysis_error;
    // Logical paths of enabled-on-disk containers. Re-evaluate selection without reopening indexes.
    std::vector<std::string> selection_paths;
};
struct PakModTokenRule {
    std::string needle, token_prefix;
    std::size_t max_digits{6};
    std::string suffix_boundaries{"/_."};
    std::vector<std::string> primary_path_fragments;
    std::string primary_extension;
    // An auxiliary asset can belong to a group without replacing its primary model.
    bool (*exclude_primary)(std::string_view path, std::string_view digits){};
};
struct PakModOwnershipRule {
    std::string path_prefix, token_prefix;
    std::size_t max_digits{6};
    bool allow_skin_suffix{};
    std::string primary_file_prefix, primary_file_suffix;
};
struct PakModCatalogPolicy {
    ModContainerFormat container_format;
    std::wstring settings_mutex_prefix{L"Local\\UE5.PakSettings."};
    PakModLayoutRules layout;
    PakModSettingsPolicy settings;
    std::vector<ModGroupFamily> name_families;
    std::vector<std::pair<std::string, std::string>> content_roots, relative_roots;
    std::vector<PakModTokenRule> token_rules;
    std::vector<PakModOwnershipRule> ownership_rules;
    std::string virtual_root{"/game/"};
    std::vector<std::string> restricted_substrings, restricted_tokens;
};

// Parses indices; custom authenticated contents are validated before index parsing.
std::vector<std::string> ReadModContainerIndex(const std::filesystem::path &file,
                                               const PakModCatalogPolicy &policy = {});
std::vector<std::string> ReadModContainerPackages(const std::filesystem::path &file,
                                                  const PakModCatalogPolicy &policy = {});
std::vector<PakModCatalogEntry> ReadPakModCatalog(const std::filesystem::path &directory,
                                                  const nlohmann::json &settings,
                                                  const PakModCatalogPolicy &policy = {});
bool PakModNameRestricted(std::string_view name, const PakModCatalogPolicy &policy = {});
// For explicit/manifest paths outside the managed mod directory, including their IoStore sidecar.
bool PakModFileRestricted(const std::filesystem::path &file,
                          const PakModCatalogPolicy &policy = {});
// Before native startup scanning, disable policy-restricted containers without deleting them.
// Throws on a failed rename so the caller cannot enable native loading after a partial operation.
void DisableRestrictedPakMods(const std::filesystem::path &directory,
                              const PakModCatalogPolicy &policy = {});
// Owned by a caller that serializes Read. Stable polls share the immutable snapshot without walking
// the directory. File notifications and selection changes invalidate it; failed watches scan
// normally.
class PakModCatalogCache {
  public:
    explicit PakModCatalogCache(PakModCatalogPolicy policy = {}) : policy_(std::move(policy)) {}
    std::shared_ptr<const std::vector<PakModCatalogEntry>> Read(
        const std::filesystem::path &directory, const nlohmann::json &settings);
    [[nodiscard]] std::uint64_t Revision() const noexcept {
        return revision_;
    }
    [[nodiscard]] std::uint64_t MetadataScans() const noexcept {
        return metadata_scans_;
    }

  private:
    PakModCatalogPolicy policy_;
    DirectoryChangeMonitor changes_;
    bool dirty_{true};
    std::uint64_t metadata_scans_{}, revision_{};
    std::filesystem::path directory_;
    std::map<std::filesystem::path, std::pair<std::filesystem::file_time_type, std::uintmax_t>>
        files_;
    nlohmann::json states_;
    bool compatibility_{};
    std::shared_ptr<std::vector<PakModCatalogEntry>> snapshot_;
};
bool PakModsConflict(const PakModCatalogEntry &a, const PakModCatalogEntry &b);
void SelectPakMod(nlohmann::json &settings, const std::vector<PakModCatalogEntry> &catalog,
                  std::string_view key, bool enabled, const PakModCatalogPolicy &policy);
// Serializes read/modify/publish across Launcher and Runtime, preserving unrelated JSON keys.
void UpdatePakModSettings(const std::vector<std::filesystem::path> &paths,
                          const std::function<void(nlohmann::json &)> &update,
                          const PakModCatalogPolicy &policy = {});
} // namespace ue5
ABC_NAMESPACE_END
