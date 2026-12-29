#include <abc/brand_config.hpp>
#include "abc/plugin_catalog.hpp"

#include "abc/plugin_compatibility_view.hpp"
#include "abc/plugin_package.hpp"
#include "plugin_manifest_file.hpp"

#include <algorithm>
#include <memory>
#include <new>
#include <unordered_map>
#include <utility>

ABC_NAMESPACE_BEGIN

std::optional<std::string> detail::ReadPluginManifestFile(const std::filesystem::path& path) {
    // A publisher may already have the old manifest open for an atomic rename.
    // Read a single file object and allow the next version to replace its name.
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    const std::unique_ptr<void, decltype(&CloseHandle)> close(file, CloseHandle);
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
        static_cast<std::uint64_t>(size.QuadPart) > kMaximumPluginManifestBytes) {
        return std::nullopt;
    }
    // Reject a short read or a file that grew during discovery.
    // Keep the same file handle across a transient allocation failure. No
    // bytes have been consumed yet and the publisher may replace the name.
    const auto capacity = static_cast<std::size_t>(size.QuadPart) + 1;
    std::string data;
    try {
        data.resize(capacity);
    } catch (const std::bad_alloc&) {
        data.resize(capacity);
    }
    DWORD bytes{};
    if (!ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &bytes, nullptr) ||
        bytes != size.QuadPart) return std::nullopt;
    data.resize(bytes);
    return data;
}

namespace {

std::string ManifestCode(PluginManifestErrorCode code) {
    return "manifest-" + std::to_string(static_cast<std::uint16_t>(code));
}

}  // namespace

bool PluginCatalogEntry::MatchesManifestFile(const std::filesystem::path& file) const {
    const auto staged = detail::ReadPluginManifestFile(file);
    return staged && *staged == manifest_bytes;
}

PluginCatalogSnapshot::PluginCatalogSnapshot(std::vector<PluginCatalogEntry> entries)
    : entries_(std::move(entries)) {
    index_.reserve(entries_.size());
    for (std::size_t index = 0; index < entries_.size(); ++index) {
        const PluginCatalogEntry& entry = entries_[index];
        if (entry.LoadCandidate() && entry.manifest) index_.emplace(entry.manifest->id, index);
    }
}

const PluginCatalogEntry* PluginCatalogSnapshot::Find(std::string_view id) const noexcept {
    const auto found = index_.find(id);
    return found == index_.end() ? nullptr : &entries_[found->second];
}

std::vector<AvailablePluginVersion> PluginCatalogSnapshot::AvailablePlugins() const {
    std::vector<AvailablePluginVersion> result;
    result.reserve(index_.size());
    for (const PluginCatalogEntry& entry : entries_) {
        if (entry.LoadCandidate() && entry.manifest) {
            result.push_back({entry.manifest->id, entry.manifest->version});
        }
    }
    std::sort(result.begin(), result.end(),
        [](const AvailablePluginVersion& left, const AvailablePluginVersion& right) {
            return left.id < right.id;
        });
    return result;
}

namespace {
using ManifestMap = std::unordered_map<std::string, PluginManifest>;

PluginCatalogSnapshot ReadCatalog(
    const std::filesystem::path& plugin_root,
    const detail::PluginCompatibilityView* compatibility,
    const PluginLoadPolicy& load_policy, ManifestMap* previous) {
    std::vector<std::filesystem::path> packages;
    std::error_code error;
    for (std::filesystem::directory_iterator iterator(plugin_root, error), end;
         !error && iterator != end; iterator.increment(error)) {
        if (iterator->path().filename() == L".cache") continue;
        if (iterator->is_directory(error) && !iterator->is_symlink(error)) {
            packages.push_back(iterator->path());
        }
        error.clear();
    }
    std::sort(packages.begin(), packages.end());

    std::optional<ManifestMap> current;
    if (previous) current.emplace().reserve(packages.size());
    std::vector<PluginCatalogEntry> entries;
    entries.reserve(packages.size());
    for (const std::filesystem::path& package : packages) {
        PluginCatalogEntry entry;
        entry.package_root = package;
        entry.manifest_file = package / L"manifest.json";
        auto text = detail::ReadPluginManifestFile(entry.manifest_file);
        if (!text) {
            entry.issues.push_back({"manifest-read", "/", "manifest.json is missing or unreadable"});
            entries.push_back(std::move(entry));
            continue;
        }
        if (previous) {
            auto saved = previous->extract(*text);
            if (saved) {
                entry.manifest = saved.mapped();
                current->insert(std::move(saved));
            }
        }
        if (!entry.manifest) {
            PluginManifestParseResult parsed = ParsePluginManifest(*text);
            if (!parsed.Ok()) {
                for (const PluginManifestDiagnostic& diagnostic : parsed.diagnostics) {
                    entry.issues.push_back(
                        {ManifestCode(diagnostic.code), diagnostic.path, diagnostic.message});
                }
                entries.push_back(std::move(entry));
                continue;
            }
            entry.manifest = std::move(parsed.manifest);
            if (current) current->try_emplace(*text, *entry.manifest);
        }
        entry.manifest_bytes = std::move(*text);
        // File availability, confinement, host policy and duplicate IDs can
        // change independently of the manifest. Always evaluate them afresh.
        const PluginPackagePathResult confined = OpenConfinedPluginPackageFile(
            package, entry.manifest->entry, true);
        if (!confined.Ok()) {
            entry.status = PluginCatalogStatus::InvalidPackage;
            entry.issues.push_back({
                "package-" + std::to_string(static_cast<std::uint16_t>(confined.error)),
                "/entry", confined.message});
            entries.push_back(std::move(entry));
            continue;
        }
        entry.entry_file = confined.path;
        entry.status = PluginCatalogStatus::Valid;
        if (compatibility) {
            entry.compatibility = detail::EvaluateCompatibilityView(*entry.manifest, *compatibility);
            if (!entry.compatibility->Compatible()) {
                entry.status = PluginCatalogStatus::Incompatible;
                for (const PluginCompatibilityIssue& issue : entry.compatibility->issues) {
                    if (!issue.blocking) continue;
                    entry.issues.push_back({
                        "compatibility-" +
                            std::to_string(static_cast<std::uint16_t>(issue.code)),
                        issue.path, issue.subject + " does not satisfy " + issue.expected});
                }
            }
        }
        if (load_policy && (!compatibility || !compatibility->load_policy)) {
            auto policy_error = load_policy(entry.manifest->id, entry.manifest->version.ToString());
            if (!policy_error.empty()) {
                entry.status = PluginCatalogStatus::Incompatible;
                entry.issues.push_back({"host-policy", "/version", std::move(policy_error)});
            }
        }
        entries.push_back(std::move(entry));
    }

    std::unordered_map<std::string_view, std::vector<std::size_t>> by_id;
    by_id.reserve(entries.size());
    for (std::size_t index = 0; index < entries.size(); ++index) {
        if (entries[index].manifest) by_id[entries[index].manifest->id].push_back(index);
    }
    for (const auto& [id, matches] : by_id) {
        if (matches.size() < 2) continue;
        for (const std::size_t index : matches) {
            entries[index].status = PluginCatalogStatus::DuplicateId;
            entries[index].issues.push_back(
                {"duplicate-id", "/id", "plugin id appears in more than one package: " + std::string(id)});
        }
    }
    if (previous) previous->swap(*current);
    return PluginCatalogSnapshot(std::move(entries));
}
}  // namespace

PluginCatalogSnapshot DiscoverPluginCatalog(
    const std::filesystem::path& plugin_root,
    const std::optional<PluginCompatibilityContext>& compatibility,
    const PluginLoadPolicy& load_policy) {
    if (!compatibility) return ReadCatalog(plugin_root, nullptr, load_policy, nullptr);
    const detail::PluginCompatibilityView view(*compatibility, compatibility->load_policy);
    return ReadCatalog(plugin_root, &view, load_policy, nullptr);
}

PluginCatalogSnapshot detail::DiscoverCompatibleCatalog(
    const std::filesystem::path& plugin_root, const PluginCompatibilityView& context) {
    return ReadCatalog(plugin_root, &context, {}, nullptr);
}

PluginCatalogSnapshot PluginCatalogReader::Read(
    const std::filesystem::path& plugin_root, const PluginLoadPolicy& load_policy) {
    return ReadCatalog(plugin_root, nullptr, load_policy, &manifests_);
}

ABC_NAMESPACE_END
