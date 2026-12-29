#include <abc/brand_config.hpp>
#include <abc/path_utf8.hpp>
#include "abc/platform_ui_model.hpp"
#if __has_include(<abc/product_compatibility.hpp>)
#include <abc/product_compatibility.hpp>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <functional>
#include <map>
#include <sstream>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace {

unsigned char AsciiLower(const unsigned char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<unsigned char>(ch + ('a' - 'A')) : ch;
}

int CompareInsensitive(const std::string_view left, const std::string_view right) noexcept {
    const std::size_t n = (std::min)(left.size(), right.size());
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned char a = AsciiLower(static_cast<unsigned char>(left[i]));
        const unsigned char b = AsciiLower(static_cast<unsigned char>(right[i]));
        if (a != b) return a < b ? -1 : 1;
    }
    if (left.size() == right.size()) return 0;
    return left.size() < right.size() ? -1 : 1;
}

bool LessInsensitive(const std::string_view left, const std::string_view right) noexcept {
    return CompareInsensitive(left, right) < 0;
}

bool EqualsInsensitive(const std::string_view left, const std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (AsciiLower(static_cast<unsigned char>(left[i])) !=
            AsciiLower(static_cast<unsigned char>(right[i]))) {
            return false;
        }
    }
    return true;
}

bool ContainsInsensitive(std::string_view value, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    if (needle.size() > value.size()) return false;
    const auto it = std::search(value.begin(), value.end(), needle.begin(), needle.end(),
        [](const char a, const char b) noexcept {
            return AsciiLower(static_cast<unsigned char>(a)) ==
                AsciiLower(static_cast<unsigned char>(b));
        });
    return it != value.end();
}

bool IsBlockingDependency(PluginDependencyState state) noexcept {
    return state != PluginDependencyState::Ready;
}

bool IsRejectedCatalog(PluginCatalogStatus status) noexcept {
    return status == PluginCatalogStatus::InvalidManifest ||
        status == PluginCatalogStatus::InvalidPackage ||
        status == PluginCatalogStatus::DuplicateId;
}

void SortAndSummarize(PlatformUiSnapshot& snapshot) {
    auto& plugins = snapshot.installed_plugins;
    const auto before = [](const auto& left, const auto& right) {
        return LessInsensitive(left.id, right.id);
    };
    if (!std::is_sorted(plugins.begin(), plugins.end(), before))
        std::sort(plugins.begin(), plugins.end(), before);

    snapshot.runtime_summary = {};
    snapshot.runtime_summary.installed = snapshot.installed_plugins.size();
    for (const auto& plugin : snapshot.installed_plugins) {
        if (plugin.IsRunning()) ++snapshot.runtime_summary.running;
        if (plugin.IsDisabled()) ++snapshot.runtime_summary.disabled;
        if (plugin.HasIssue()) ++snapshot.runtime_summary.issues;
    }
}

void SetCatalogState(InstalledPluginView& view, const PluginCatalogEntry& entry) {
    view.has_catalog_entry = true;
    view.catalog_status = entry.status;
    view.catalog_issues = entry.issues;
    if (!entry.issues.empty()) {
        view.catalog_reason = entry.issues.front().message;
    }
    if (entry.manifest) {
        const auto& manifest = *entry.manifest;
        if (view.id.empty()) view.id = manifest.id;
        if (view.name.empty()) view.name = manifest.name;
        view.description = manifest.description;
        if (view.author.empty()) view.author = manifest.author;
        // Repository updates compare against the installed package manifest.
        // A loaded descriptor may still describe the previous generation while
        // the catalog worker is publishing a package replacement.
        view.version = manifest.version.ToString();
        view.audience = manifest.audience;
        if (view.source.empty()) view.source = entry.entry_file;
        if (view.package_directory.empty()) view.package_directory = entry.package_root;
        view.dependencies = manifest.dependencies;
        view.dependency_ids.clear();
        view.dependency_ids.reserve(manifest.dependencies.size());
        for (const auto& dependency : manifest.dependencies) view.dependency_ids.push_back(dependency.id);
    }
    if (entry.compatibility) {
        view.compatibility_result = entry.compatibility;
        view.compatible = entry.compatibility->Compatible();
        view.compatibility_issues = entry.compatibility->issues;
        if (!view.compatible && view.catalog_reason.empty() &&
            !view.compatibility_issues.empty()) {
            view.catalog_reason = view.compatibility_issues.front().path;
        }
    }
}

void SetDependencyState(InstalledPluginView& view, const PluginDependencyNode* node) {
    if (node == nullptr) return;
    view.dependency_state = node->state;
    if (view.catalog_reason.empty() && !node->diagnostics.empty()) {
        view.catalog_reason = node->diagnostics.front();
    }
}

void ApplyMetadataState(
    InstalledPluginView& view,
    const PluginCatalogEntry* entry,
    const PluginEnablementDecision* decision) {
    if (entry != nullptr && IsRejectedCatalog(entry->status)) {
        view.enabled = false;
        view.state = entry->status == PluginCatalogStatus::InvalidManifest ||
                entry->status == PluginCatalogStatus::InvalidPackage ||
                entry->status == PluginCatalogStatus::DuplicateId
            ? "rejected"
            : "incompatible";
        if (view.status_reason.empty()) view.status_reason = view.catalog_reason;
        return;
    }
    if (entry != nullptr && entry->status == PluginCatalogStatus::Incompatible) {
        view.enabled = false;
        view.state = "incompatible";
        if (view.status_reason.empty()) view.status_reason = view.catalog_reason;
        return;
    }
    if (IsBlockingDependency(view.dependency_state)) {
        view.enabled = false;
        view.state = "dependency-blocked";
        if (view.status_reason.empty()) view.status_reason = view.catalog_reason;
        return;
    }
    if (decision != nullptr) {
        view.enablement_configured = decision->configured;
        view.enablement_default_enabled = decision->enabled;
        view.enabled = decision->enabled;
        // A disabled switch must not turn a failed or quarantined generation
        // into a healthy, inactive plugin in the issue list.
        if (!decision->enabled && !view.HasIssue()) {
            view.state = "disabled";
            if (view.status_reason.empty()) view.status_reason = decision->reason;
            return;
        }
    }
    if (!view.has_runtime_view && view.state.empty()) {
        view.state = "not-loaded";
        if (view.status_reason.empty()) view.status_reason = "catalog entry is not active";
    }
}

std::string_view SortKeyView(
    const InstalledPluginView& plugin, const PlatformUiPluginSort sort) noexcept {
    switch (sort) {
    case PlatformUiPluginSort::State: return plugin.state;
    case PlatformUiPluginSort::Author: return plugin.author;
    case PlatformUiPluginSort::Name: return plugin.name;
    }
    return {};
}

bool PluginSortsBefore(
    const InstalledPluginView& left, const InstalledPluginView& right,
    const PlatformUiPluginSort sort) noexcept {
    const int cmp = CompareInsensitive(SortKeyView(left, sort), SortKeyView(right, sort));
    if (cmp != 0) return cmp < 0;
    return LessInsensitive(left.id, right.id);
}

bool SameControlPath(const std::filesystem::path& left, const std::filesystem::path& right) noexcept {
    // Most refreshes preserve the exact spelling. Only parse components for
    // equivalent paths written with different separators.
    return left.native() == right.native() || left == right;
}

bool SamePluginControlState(
    const InstalledPluginView& left, const InstalledPluginView& right) noexcept {
    return left.id == right.id && left.generation == right.generation &&
        left.state == right.state && left.enabled == right.enabled &&
        left.visible == right.visible && left.visibility_control == right.visibility_control &&
        left.has_runtime_view == right.has_runtime_view &&
        left.has_catalog_entry == right.has_catalog_entry &&
        left.catalog_status == right.catalog_status && left.compatible == right.compatible &&
        left.dependency_state == right.dependency_state &&
        std::equal(left.dependencies.begin(), left.dependencies.end(),
            right.dependencies.begin(), right.dependencies.end(), [](const auto& left, const auto& right) {
                return left.id == right.id && left.version_expression == right.version_expression &&
                    left.optional == right.optional;
            }) &&
        left.dependency_ids == right.dependency_ids && left.version == right.version &&
        SameControlPath(left.package_directory, right.package_directory) && SameControlPath(left.source, right.source);
}

bool SameInstalledControlState(
    const PlatformUiSnapshot& left, const PlatformUiSnapshot& right) noexcept {
    if (left.installed_plugins.size() != right.installed_plugins.size()) return false;
    // Snapshot builders publish canonical order. The fast path makes normal
    // telemetry refresh linear; a reordered provider still describes the same state.
    if (std::equal(left.installed_plugins.begin(), left.installed_plugins.end(),
            right.installed_plugins.begin(), SamePluginControlState)) {
        return true;
    }
    return std::is_permutation(left.installed_plugins.begin(), left.installed_plugins.end(),
        right.installed_plugins.begin(), right.installed_plugins.end(), SamePluginControlState);
}

}  // namespace

PlatformUiPluginState InstalledPluginView::UiState() const noexcept {
    if (has_catalog_entry) {
        if (catalog_status == PluginCatalogStatus::Incompatible) {
            return PlatformUiPluginState::Incompatible;
        }
        if (IsRejectedCatalog(catalog_status)) return PlatformUiPluginState::Rejected;
    }
    if (dependency_state != PluginDependencyState::Ready) {
        return PlatformUiPluginState::DependencyBlocked;
    }
    const std::string_view s = this->state;
    if (EqualsInsensitive(s, "active") || EqualsInsensitive(s, "running")) {
        return PlatformUiPluginState::Active;
    }
    if (EqualsInsensitive(s, "loaded")) return PlatformUiPluginState::Loaded;
    if (EqualsInsensitive(s, "disabled") || EqualsInsensitive(s, "not-loaded")) {
        return PlatformUiPluginState::Disabled;
    }
    if (EqualsInsensitive(s, "faulted") || EqualsInsensitive(s, "fault")) {
        return PlatformUiPluginState::Faulted;
    }
    if (EqualsInsensitive(s, "quarantined") || EqualsInsensitive(s, "quarantine")) {
        return PlatformUiPluginState::Quarantined;
    }
    if (EqualsInsensitive(s, "waiting-for-service") || EqualsInsensitive(s, "waiting")) {
        return PlatformUiPluginState::WaitingForService;
    }
    if (EqualsInsensitive(s, "rejected")) return PlatformUiPluginState::Rejected;
    if (EqualsInsensitive(s, "dependency-blocked") || EqualsInsensitive(s, "blocked")) {
        return PlatformUiPluginState::DependencyBlocked;
    }
    if (EqualsInsensitive(s, "incompatible")) return PlatformUiPluginState::Incompatible;
    if (EqualsInsensitive(s, "stopping")) return PlatformUiPluginState::Stopping;
    if (!enabled && !has_runtime_view) return PlatformUiPluginState::Disabled;
    return PlatformUiPluginState::Unknown;
}

bool InstalledPluginView::IsRunning() const noexcept {
    return enabled && UiState() == PlatformUiPluginState::Active;
}

bool InstalledPluginView::IsDisabled() const noexcept {
    const auto typed_state = UiState();
    // Rejected, blocked, and quarantined entries are issues,
    // not ordinary user-disabled entries, even though they cannot run.
    return typed_state == PlatformUiPluginState::Disabled ||
        (typed_state == PlatformUiPluginState::Unknown && !enabled && status_reason.empty());
}

bool InstalledPluginView::HasIssue() const noexcept {
    switch (UiState()) {
    case PlatformUiPluginState::Faulted:
    case PlatformUiPluginState::Quarantined:
    case PlatformUiPluginState::WaitingForService:
    case PlatformUiPluginState::Rejected:
    case PlatformUiPluginState::DependencyBlocked:
    case PlatformUiPluginState::Incompatible:
    case PlatformUiPluginState::Stopping:
        return true;
    default:
        break;
    }
    return enabled && !status_reason.empty() && !IsRunning();
}

std::string_view InstalledPluginView::Reason() const noexcept {
    if (!status_reason.empty()) return status_reason;
    if (!catalog_reason.empty()) return catalog_reason;
    switch (UiState()) {
    case PlatformUiPluginState::Rejected: return "catalog entry was rejected";
    case PlatformUiPluginState::Incompatible: return "plugin is incompatible with this runtime";
    case PlatformUiPluginState::DependencyBlocked: return "a dependency is unavailable";
    case PlatformUiPluginState::WaitingForService: return "required service is not ready";
    default: return {};
    }
}

RepositoryPluginInstallState ResolveRepositoryPluginInstallState(
    const InstalledPluginView* installed,
    const RepositoryPluginView& available) {
    RepositoryPluginInstallState state;
    state.installed = installed != nullptr;
    if (installed != nullptr) {
        const auto current = ParseSemanticVersion(installed->version);
        const auto candidate = ParseSemanticVersion(available.entry.version);
        state.update_available = current && candidate &&
            CompareSemanticVersionPrecedence(*current, *candidate) < 0;
    }
    return state;
}

void EngineCompatibilitySnapshot::NormalizeLevel() noexcept {
    bool any_available = false;
    bool any_attempted = false;
    bool all_validated = true;
    for (const auto& feature : features) {
        if (!feature.attempted) continue;
        any_attempted = true;
        any_available = any_available || feature.available;
        all_validated = all_validated && feature.available && feature.validated;
    }
#if __has_include(<abc/product_compatibility.hpp>)
    // A successful subset cannot establish support for the entire host.
    if (level == CompatibilityLevel::Supported && all_validated) {
        all_validated = std::ranges::all_of(abc_product::required_features, [this](std::string_view id) {
            const auto* feature = FindFeature(id);
            return feature && feature->available && feature->validated;
        });
    }
#endif
    if (level == CompatibilityLevel::Supported && (!any_attempted || !all_validated)) {
        level = any_available ? CompatibilityLevel::Partial : CompatibilityLevel::CoreOnly;
    }
    if (level == CompatibilityLevel::Partial && !any_available) {
        level = CompatibilityLevel::CoreOnly;
    }
}

const EngineFeatureSnapshot* EngineCompatibilitySnapshot::FindFeature(std::string_view id) const noexcept {
    const auto found = std::find_if(features.begin(), features.end(), [&](const auto& feature) {
        return feature.id == id;
    });
    return found == features.end() ? nullptr : &*found;
}

const InstalledPluginView* PlatformUiSnapshot::FindPlugin(std::string_view id) const noexcept {
    const auto found = std::find_if(installed_plugins.begin(), installed_plugins.end(),
        [&](const auto& plugin) { return plugin.id == id; });
    return found == installed_plugins.end() ? nullptr : &*found;
}

std::string_view ToString(PlatformUiRoute route) noexcept {
    switch (route) {
    case PlatformUiRoute::Plugins: return "plugins";
    case PlatformUiRoute::Compatibility: return ABC_UI_COMPATIBILITY_ROUTE_KEY;
    case PlatformUiRoute::Diagnostics: return "diagnostics";
    case PlatformUiRoute::Settings: return "settings";
    }
    return "unknown";
}

std::string_view ToString(PlatformUiPluginState state) noexcept {
    switch (state) {
    case PlatformUiPluginState::Unknown: return "unknown";
    case PlatformUiPluginState::Active: return "active";
    case PlatformUiPluginState::Loaded: return "loaded";
    case PlatformUiPluginState::Disabled: return "disabled";
    case PlatformUiPluginState::Faulted: return "faulted";
    case PlatformUiPluginState::Quarantined: return "quarantined";
    case PlatformUiPluginState::WaitingForService: return "waiting-for-service";
    case PlatformUiPluginState::Rejected: return "rejected";
    case PlatformUiPluginState::DependencyBlocked: return "dependency-blocked";
    case PlatformUiPluginState::Incompatible: return "incompatible";
    case PlatformUiPluginState::Stopping: return "stopping";
    }
    return "unknown";
}

std::string_view ToString(PlatformUiResultCode code) noexcept {
    switch (code) {
    case PlatformUiResultCode::None: return "none";
    case PlatformUiResultCode::Accepted: return "accepted";
    case PlatformUiResultCode::InvalidIntent: return "invalid-intent";
    case PlatformUiResultCode::DuplicateIntent: return "duplicate-intent";
    case PlatformUiResultCode::RevisionConflict: return "revision-conflict";
    case PlatformUiResultCode::SubjectNotFound: return "subject-not-found";
    case PlatformUiResultCode::PreflightRequired: return "preflight-required";
    case PlatformUiResultCode::PreflightBlocked: return "preflight-blocked";
    case PlatformUiResultCode::Busy: return "busy";
    case PlatformUiResultCode::ProviderUnavailable: return "provider-unavailable";
    case PlatformUiResultCode::BackendFailure: return "backend-failure";
    }
    return "invalid";
}

std::string_view ToString(PluginOperationReason reason) noexcept {
    switch (reason) {
    case PluginOperationReason::None: return "none";
    case PluginOperationReason::Active: return "active";
    case PluginOperationReason::Disabled: return "disabled";
    case PluginOperationReason::NotFound: return "not-found";
    case PluginOperationReason::Rejected: return "rejected";
    case PluginOperationReason::Incompatible: return "incompatible";
    case PluginOperationReason::DependencyBlocked: return "dependency-blocked";
    case PluginOperationReason::RevisionConflict: return "revision-conflict";
    case PluginOperationReason::DuplicateIntent: return "duplicate-intent";
    case PluginOperationReason::PreflightRequired: return "preflight-required";
    case PluginOperationReason::ProviderUnavailable: return "provider-unavailable";
    case PluginOperationReason::BackendFailure: return "backend-failure";
    case PluginOperationReason::GenerationChanged: return "generation-changed";
    case PluginOperationReason::NotSupported: return "not-supported";
    case PluginOperationReason::AlreadyPending: return "already-pending";
    }
    return "unknown";
}

PlatformUiPluginState ClassifyPluginState(std::string_view state) noexcept {
    InstalledPluginView view;
    view.state = std::string(state);
    view.has_runtime_view = true;
    return view.UiState();
}

PlatformUiPluginMutation ResolvePlatformUiMutation(
    const PlatformUiIntent& intent) noexcept {
    if (intent.kind == PlatformUiIntentKind::SetPluginEnabled) {
        return intent.bool_value ? PlatformUiPluginMutation::Enable
                                 : PlatformUiPluginMutation::Disable;
    }
    if (intent.kind == PlatformUiIntentKind::ReloadPlugin) {
        return PlatformUiPluginMutation::Reload;
    }
    if (intent.kind == PlatformUiIntentKind::ReloadAllInstalled) {
        return PlatformUiPluginMutation::ReloadAll;
    }
    if (intent.kind == PlatformUiIntentKind::SetPluginVisible) {
        return PlatformUiPluginMutation::SetVisible;
    }
    return intent.mutation;
}

bool IsMutationIntent(PlatformUiIntentKind kind) noexcept {
    return kind == PlatformUiIntentKind::PlanPluginMutation ||
        kind == PlatformUiIntentKind::SetPluginEnabled ||
        kind == PlatformUiIntentKind::ReloadPlugin ||
        kind == PlatformUiIntentKind::ReloadAllInstalled ||
        kind == PlatformUiIntentKind::SetPluginVisible;
}

bool MatchesPluginSearch(const InstalledPluginView& plugin, std::string_view search) noexcept {
    if (search.empty()) return true;
    return ContainsInsensitive(plugin.id, search) || ContainsInsensitive(plugin.name, search) ||
        ContainsInsensitive(plugin.description, search) ||
        ContainsInsensitive(plugin.author, search) || ContainsInsensitive(plugin.version, search) ||
        ContainsInsensitive(plugin.state, search) || ContainsInsensitive(plugin.status_reason, search) ||
        ContainsInsensitive(plugin.catalog_reason, search);
}

bool MatchesPluginSearch(const RepositoryPluginView& plugin, std::string_view search) noexcept {
    return ContainsInsensitive(plugin.entry.internal_name, search) ||
        ContainsInsensitive(plugin.entry.name, search);
}

bool MatchesPluginFilter(
    const InstalledPluginView& plugin, PlatformUiPluginFilter filter,
    const std::unordered_set<std::string>& favorites) noexcept {
    switch (filter) {
    case PlatformUiPluginFilter::All: return true;
    case PlatformUiPluginFilter::Running: return plugin.IsRunning();
    case PlatformUiPluginFilter::Disabled: return plugin.IsDisabled();
    case PlatformUiPluginFilter::Issues: return plugin.HasIssue();
    case PlatformUiPluginFilter::Favorites: return favorites.contains(plugin.id);
    }
    return false;
}

namespace {
std::vector<const InstalledPluginView*> FilterAndSortPluginRows(
    const std::vector<InstalledPluginView>& plugins,
    std::string_view search,
    PlatformUiPluginFilter filter,
    PlatformUiPluginSort sort,
    bool include_developer,
    const std::unordered_set<std::string>& favorites) {
    std::vector<const InstalledPluginView*> result;
    result.reserve(plugins.size());
    for (const auto& plugin : plugins) {
        if (!include_developer && plugin.audience == PluginAudience::Developer) continue;
        if (MatchesPluginSearch(plugin, search) &&
            MatchesPluginFilter(plugin, filter, favorites)) {
            result.push_back(&plugin);
        }
    }
    std::stable_sort(result.begin(), result.end(), [&](const auto& left, const auto& right) {
        return PluginSortsBefore(*left, *right, sort);
    });
    return result;
}
}  // namespace

std::vector<InstalledPluginView> FilterAndSortPlugins(
    const std::vector<InstalledPluginView>& plugins,
    std::string_view search,
    PlatformUiPluginFilter filter,
    PlatformUiPluginSort sort,
    bool include_developer,
    const std::unordered_set<std::string>& favorites) {
    const auto rows = FilterAndSortPluginRows(
        plugins, search, filter, sort, include_developer, favorites);
    std::vector<InstalledPluginView> result;
    result.reserve(rows.size());
    for (const auto* plugin : rows) result.push_back(*plugin);
    return result;
}

std::vector<std::string> FilteredPluginIds(
    const std::vector<InstalledPluginView>& plugins,
    std::string_view search,
    PlatformUiPluginFilter filter,
    PlatformUiPluginSort sort,
    bool include_developer,
    const std::unordered_set<std::string>& favorites) {
    const auto filtered = FilterAndSortPluginRows(
        plugins, search, filter, sort, include_developer, favorites);
    std::vector<std::string> result;
    result.reserve(filtered.size());
    for (const auto* plugin : filtered) result.push_back(plugin->id);
    return result;
}

std::size_t PlatformUiPluginFilterCounts::For(PlatformUiPluginFilter filter) const noexcept {
    switch (filter) {
    case PlatformUiPluginFilter::All: return all;
    case PlatformUiPluginFilter::Running: return running;
    case PlatformUiPluginFilter::Disabled: return disabled;
    case PlatformUiPluginFilter::Issues: return issues;
    case PlatformUiPluginFilter::Favorites: return favorites;
    }
    return 0;
}

PlatformUiPluginFilterCounts CountFilteredPlugins(
    const std::vector<InstalledPluginView>& plugins, std::string_view search,
    bool include_developer, const std::unordered_set<std::string>& favorites) {
    PlatformUiPluginFilterCounts result;
    for (const auto& plugin : plugins) {
        if (!include_developer && plugin.audience == PluginAudience::Developer) continue;
        if (!MatchesPluginSearch(plugin, search)) continue;
        ++result.all;
        if (plugin.IsRunning()) ++result.running;
        if (plugin.IsDisabled()) ++result.disabled;
        if (plugin.HasIssue()) ++result.issues;
        if (favorites.contains(plugin.id)) ++result.favorites;
    }
    return result;
}

std::string ReconcilePluginSelection(
    const std::vector<InstalledPluginView>& sorted_plugins,
    std::string_view previous_selection) {
    if (!previous_selection.empty()) {
        const auto found = std::find_if(sorted_plugins.begin(), sorted_plugins.end(),
            [&](const auto& plugin) { return plugin.id == previous_selection; });
        if (found != sorted_plugins.end()) return std::string(previous_selection);
    }
    return sorted_plugins.empty() ? std::string{} : sorted_plugins.front().id;
}

void ReconcileUiStateSelection(
    const PlatformUiSnapshot& snapshot, PlatformUiState& state,
    bool include_developer) {
    const InstalledPluginView* best = nullptr;
    for (const auto& plugin : snapshot.installed_plugins) {
        if (!include_developer && plugin.audience == PluginAudience::Developer) continue;
        if (!MatchesPluginSearch(plugin, state.search) ||
            !MatchesPluginFilter(plugin, state.plugin_filter, state.favorite_plugin_ids)) {
            continue;
        }
        if (!state.selected_plugin_id.empty() && plugin.id == state.selected_plugin_id) {
            return;
        }
        if (best == nullptr || PluginSortsBefore(plugin, *best, state.plugin_sort)) {
            best = &plugin;
        }
    }
    state.selected_plugin_id = best != nullptr ? best->id : std::string{};
}

PlatformUiSnapshot BuildPlatformUiSnapshot(
    std::uint64_t revision, std::vector<PluginView> runtime_plugins) {
    PlatformUiSnapshot snapshot;
    snapshot.revision = revision;
    snapshot.installed_plugins.reserve(runtime_plugins.size());
    for (auto& runtime : runtime_plugins) {
        snapshot.installed_plugins.emplace_back(std::move(runtime));
    }
    SortAndSummarize(snapshot);
    return snapshot;
}

PlatformUiSnapshot BuildPlatformUiSnapshot(
    std::uint64_t revision,
    std::vector<PluginView> runtime_plugins,
    const PluginCatalogSnapshot& catalog,
    const PluginDependencyPlan& dependencies,
    const std::map<std::string, PluginEnablementDecision, std::less<>>& enablement,
    const PluginDisplayNameMap& display_names,
    const PluginDescriptionMap& descriptions) {
    PlatformUiSnapshot snapshot;
    snapshot.revision = revision;

    // Join lightweight references before moving the much larger diagnostic
    // records. Equal IDs retain input order: the last runtime wins, then each
    // catalog record contributes its status in discovery order.
    struct Source {
        std::string_view id;
        PluginView* runtime;
        const PluginCatalogEntry* entry;
    };
    std::vector<Source> sources;
    sources.reserve(runtime_plugins.size() + catalog.Entries().size());
    for (auto& runtime : runtime_plugins) {
        if (!runtime.id.empty()) sources.push_back({runtime.id, &runtime, nullptr});
    }
    std::vector<std::string> directory_ids;
    for (const auto& entry : catalog.Entries()) {
        auto id = entry.Id();
        if (id.empty()) {
            if (directory_ids.empty()) directory_ids.reserve(catalog.Entries().size());
            id = directory_ids.emplace_back(PathToUtf8(entry.package_root.filename()));
        }
        if (!id.empty()) sources.push_back({id, nullptr, &entry});
    }
    std::ranges::stable_sort(sources, {}, &Source::id);
    auto& rows = snapshot.installed_plugins;
    rows.reserve((std::max)(runtime_plugins.size(), catalog.Entries().size()));
    const bool ordered = std::ranges::is_sorted(dependencies.nodes, {}, &PluginDependencyNode::id);
    auto node = dependencies.nodes.begin();
    for (auto it = sources.begin(); it != sources.end(); ++it) {
        if (it->runtime) {
            const auto next = it + 1;
            if (next != sources.end() && next->runtime && next->id == it->id) continue;
            rows.emplace_back(std::move(*it->runtime));
            continue;
        }
        const auto& entry = *it->entry;
        if (rows.empty() || rows.back().id != it->id) {
            auto& view = rows.emplace_back();
            view.id = it->id;
            if (!entry.manifest) view.name = view.id;
            view.source = entry.entry_file;
            view.package_directory = entry.package_root;
            view.state.clear();
            view.enabled = false;
            view.visible = false;
        }
        auto& view = rows.back();
        SetCatalogState(view, entry);
        if (ordered) {
            while (node != dependencies.nodes.end() && node->id < it->id) ++node;
            if (node != dependencies.nodes.end() && node->id == it->id) SetDependencyState(view, &*node);
        } else {
            SetDependencyState(view, dependencies.Find(it->id));
        }
        const auto decision = enablement.find(it->id);
        ApplyMetadataState(view, &entry, decision == enablement.end() ? nullptr : &decision->second);
    }

    for (auto& view : snapshot.installed_plugins) {
        const auto display_name = display_names.find(view.id);
        if (display_name != display_names.end() && !display_name->second.empty()) {
            view.name = display_name->second;
        }
        const auto description = descriptions.find(view.id);
        if (description != descriptions.end() && !description->second.empty()) {
            view.description = description->second;
        }
        if (!view.has_catalog_entry) {
            if (view.state.empty()) view.state = view.enabled ? "active" : "disabled";
            continue;
        }
        if (view.state.empty()) view.state = view.has_runtime_view ? "loaded" : "not-loaded";
    }
    SortAndSummarize(snapshot);
    return snapshot;
}

PlatformUiModel::PlatformUiModel() = default;

PlatformUiModel::PlatformUiModel(PlatformUiSnapshot snapshot)
    : snapshot_(std::move(snapshot)) {
    ReconcileUiStateSelection(snapshot_, state_);
}

void PlatformUiModel::Publish(PlatformUiSnapshot snapshot) {
    snapshot.revision = snapshot_.revision +
        (snapshot_.revision == 0 || !SameInstalledControlState(snapshot_, snapshot) ? 1U : 0U);
    snapshot_ = std::move(snapshot);
    ReconcileUiStateSelection(snapshot_, state_);
    pending_operations_.erase(
        std::remove_if(pending_operations_.begin(), pending_operations_.end(), [&](const auto& pending) {
            return std::any_of(snapshot_.operation_results.begin(), snapshot_.operation_results.end(),
                [&](const auto& completed) { return completed.operation_id == pending.operation_id; });
        }), pending_operations_.end());
}

void PlatformUiModel::PublishStatus(
    PlatformDiagnosticsSummary diagnostics, RepositoryCoordinatorSnapshot repository,
    const std::span<const PluginView> visibility) {
    if (!visibility.empty()) {
        bool changed = false;
        for (auto& installed : snapshot_.installed_plugins) {
            if (!installed.has_runtime_view) continue;
            const auto matches = std::ranges::equal_range(visibility, installed.id, {}, &PluginView::id);
            const auto row = std::ranges::find(matches, installed.generation, &PluginView::generation);
            if (row == matches.end() || row->visible == installed.visible) continue;
            installed.visible = row->visible;
            changed = true;
        }
        if (changed) ++snapshot_.revision;
    }
    snapshot_.diagnostics = std::move(diagnostics);
    snapshot_.repository = std::move(repository);
    ReconcileUiStateSelection(snapshot_, state_);
}

std::vector<const InstalledPluginView*> PlatformUiModel::VisiblePluginRows(bool include_developer) const {
    return FilterAndSortPluginRows(snapshot_.installed_plugins, state_.search,
        state_.plugin_filter, state_.plugin_sort, include_developer,
        state_.favorite_plugin_ids);
}

std::vector<InstalledPluginView> PlatformUiModel::VisiblePlugins(
    bool include_developer) const {
    return FilterAndSortPlugins(snapshot_.installed_plugins, state_.search,
        state_.plugin_filter, state_.plugin_sort, include_developer,
        state_.favorite_plugin_ids);
}

PlatformUiPluginFilterCounts PlatformUiModel::FilterCounts(
    bool include_developer) const {
    return CountFilteredPlugins(
        snapshot_.installed_plugins, state_.search, include_developer,
        state_.favorite_plugin_ids);
}

PlatformUiIntent PlatformUiModel::NewIntent(
    PlatformUiIntentKind kind, std::string subject_id, PlatformUiPluginMutation mutation) {
    PlatformUiIntent intent;
    intent.intent_id = next_intent_id_++;
    intent.expected_revision = snapshot_.revision;
    intent.kind = kind;
    intent.mutation = mutation;
    intent.subject_id = std::move(subject_id);
    return intent;
}

PlatformUiIntentSubmission PlatformUiModel::Submit(PlatformUiIntent intent) {
    if (intent.intent_id == 0) intent.intent_id = next_intent_id_++;
    else next_intent_id_ = std::max(next_intent_id_, intent.intent_id + 1);
    if (intent.expected_revision == 0 && snapshot_.revision == 0) {
        intent.expected_revision = snapshot_.revision;
    }
    const auto validation = ValidatePlatformUiIntent(snapshot_, intent, submitted_intents_);
    PlatformUiIntentSubmission result;
    result.code = validation.code;
    result.reason = validation.reason;
    result.preflight = validation.preflight;
    if (!validation.accepted) return result;
    result.accepted = true;
    result.operation_id = next_operation_id_++;
    pending_operations_.push_back(MakeSubmittedOperation(
        intent,
        validation.preflight ? &*validation.preflight : nullptr,
        result.operation_id,
        snapshot_.revision));
    submitted_intents_.insert(intent.intent_id);
    return result;
}

void PlatformUiModel::ApplyOperationResult(PlatformUiOperationResult result) {
    pending_operations_.erase(
        std::remove_if(pending_operations_.begin(), pending_operations_.end(), [&](const auto& pending) {
            const bool operation_match = result.operation_id != 0 &&
                pending.operation_id == result.operation_id;
            const bool intent_match = result.intent_id != 0 &&
                pending.intent_id == result.intent_id;
            return operation_match || intent_match;
        }), pending_operations_.end());
    snapshot_.operation_results.push_back(std::move(result));
}

ABC_NAMESPACE_END
