#include <abc/brand_config.hpp>
#include <abc/file_move.hpp>
#include "abc/plugin_enablement.hpp"

#include <Windows.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <set>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace {

constexpr std::size_t kMaxEntries = 10000;
constexpr std::size_t kMaxFileBytes = 1024U * 1024U;

bool LoadPluginStates(
    const nlohmann::json& json, PluginEnablementState& state, std::string* error) {
    if (!json.is_object() || json.size() > kMaxEntries) {
        if (error) *error = "plugin enablement map is invalid";
        return false;
    }
    for (auto iterator = json.begin(); iterator != json.end(); ++iterator) {
        // JSON schema maxLength counts code points. The parser has validated UTF-8.
        const auto& key = iterator.key();
        if (!iterator.value().is_boolean() || key.empty() ||
            (key.size() > 255 && std::ranges::count_if(key, [](unsigned char ch) {
                return (ch & 0xc0) != 0x80;
            }) > 255)) {
            if (error) *error = "plugin enablement entry is invalid";
            return false;
        }
        state.plugins.emplace(key, iterator.value().get<bool>());
    }
    return true;
}

void SetDependencies(
    const PluginCatalogSnapshot& catalog, PluginEnablementState& state,
    std::string_view id, std::set<std::string>& visited) {
    if (!visited.insert(std::string(id)).second) return;
    state.plugins[std::string(id)] = true;
    const auto* entry = catalog.Find(id);
    if (entry == nullptr || !entry->manifest) return;
    for (const auto& dependency : entry->manifest->dependencies) {
        if (!dependency.optional) SetDependencies(catalog, state, dependency.id, visited);
    }
}

void DisableDependents(
    const PluginCatalogSnapshot& catalog, PluginEnablementState& state,
    std::string_view id, std::set<std::string>& visited) {
    if (!visited.insert(std::string(id)).second) return;
    state.plugins[std::string(id)] = false;
    for (const auto& candidate : catalog.Entries()) {
        if (!candidate.manifest) continue;
        const bool depends = std::any_of(
            candidate.manifest->dependencies.begin(), candidate.manifest->dependencies.end(),
            [&](const auto& dependency) { return !dependency.optional && dependency.id == id; });
        if (depends) DisableDependents(catalog, state, candidate.manifest->id, visited);
    }
}

}  // namespace

PluginEnablementStore::PluginEnablementStore(std::filesystem::path file)
    : file_(std::move(file)) {}

bool PluginEnablementStore::Load(std::string* error) {
    try {
        std::error_code file_error;
        if (!std::filesystem::exists(file_, file_error)) {
            if (file_error) {
                if (error) *error = file_error.message();
                return false;
            }
            // Publish the default before replacing the last usable decisions.
            if (!PluginEnablementStore(file_).Save(error)) return false;
            state_ = {};
            return true;
        }
        std::ifstream input(file_, std::ios::binary | std::ios::ate);
        const std::streamoff size = input.tellg();
        if (size < 0 || size > static_cast<std::streamoff>(kMaxFileBytes)) {
            if (error) *error = size < 0 ? "plugin enablement file is unreadable" : "plugin enablement file is too large";
            return false;
        }
        // A raw NUL is not JSON, but the parser treats it as end of input.
        std::string document(static_cast<std::size_t>(size), '\0');
        if (!input.seekg(0).read(document.data(), size) || document.find('\0') != std::string::npos) {
            if (error) *error = "plugin enablement document is invalid";
            return false;
        }
        const nlohmann::json json = nlohmann::json::parse(document);
        if (!json.is_object() || json.size() != 3 ||
            !json.contains("schemaVersion") || json.at("schemaVersion") != 1 ||
            !json.contains("defaultEnabled") || !json.at("defaultEnabled").is_boolean() ||
            !json.contains("plugins")) {
            if (error) *error = "plugin enablement document is invalid";
            return false;
        }
        PluginEnablementState loaded;
        loaded.default_enabled = json.at("defaultEnabled").get<bool>();
        if (!LoadPluginStates(json.at("plugins"), loaded, error)) return false;
        state_ = std::move(loaded);
        return true;
    } catch (const std::exception& exception) {
        if (error) *error = exception.what();
        return false;
    }
}

bool PluginEnablementStore::Save(std::string* error) const {
    try {
        if (state_.plugins.size() > kMaxEntries) {
            if (error) *error = "plugin enablement map is too large";
            return false;
        }
        nlohmann::json plugins = nlohmann::json::object();
        for (const auto& [id, enabled] : state_.plugins) plugins[id] = enabled;
        nlohmann::json json{{"schemaVersion", 1},
            {"defaultEnabled", state_.default_enabled}, {"plugins", std::move(plugins)}};
        // An imported compact file may already be close to the reader's limit.
        // Prefer readable JSON, then omit whitespace if that keeps the edit valid.
        auto payload = json.dump(2);
        if (payload.size() >= kMaxFileBytes) payload = json.dump();
        if (payload.size() > kMaxFileBytes) {
            if (error) *error = "plugin enablement file is too large";
            return false;
        }
        if (payload.size() < kMaxFileBytes) payload.push_back('\n');
        std::error_code file_error;
        if (file_.has_parent_path()) {
            std::filesystem::create_directories(file_.parent_path(), file_error);
            if (file_error) throw std::runtime_error("enablement directory create failed");
        }
        const auto temporary = file_.wstring() + L".tmp-" + std::to_wstring(GetCurrentProcessId());
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        // Cleanup only applies to an output we actually opened.
        if (!output.is_open()) throw std::runtime_error("plugin enablement write failed");
        output << payload;
        output.flush();
        output.close();
        if (output) MoveFileWithSharingRetry(temporary, file_, file_error, MOVEFILE_REPLACE_EXISTING);
        if (!output || file_error) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            if (file_error) throw std::system_error(file_error, "plugin enablement publish failed");
            throw std::runtime_error("plugin enablement write failed");
        }
        return true;
    } catch (const std::exception& exception) {
        if (error) *error = exception.what();
        return false;
    }
}

bool PluginEnablementStore::SetPluginEnabled(
    const PluginCatalogSnapshot& catalog, std::string_view plugin_id,
    bool enabled, std::string* error) {
    if (catalog.Find(plugin_id) == nullptr) {
        if (error) *error = "plugin is not present in the catalog";
        return false;
    }
    auto previous = state_.plugins;
    std::set<std::string> visited;
    if (enabled) SetDependencies(catalog, state_, plugin_id, visited);
    else DisableDependents(catalog, state_, plugin_id, visited);
    if (Save(error)) return true;
    state_.plugins.swap(previous);
    return false;
}

std::map<std::string, PluginEnablementDecision, std::less<>>
PluginEnablementStore::Resolve(const PluginCatalogSnapshot& catalog) const {
    std::map<std::string, PluginEnablementDecision, std::less<>> decisions;
    bool enabled_parent{}, disabled{};
    std::set<std::string_view> blocked;
    // Map nodes remain stable as the rest of the catalog is inserted.
    std::vector<std::pair<const PluginManifest*, PluginEnablementDecision*>> pending;
    for (const auto& entry : catalog.Entries()) {
        if (!entry.manifest) continue;
        const auto& id = entry.manifest->id;
        const auto configured = state_.plugins.find(id);
        const bool explicit_choice = configured != state_.plugins.end();
        const bool enabled = explicit_choice ? configured->second : state_.default_enabled;
        auto& choice = decisions[id];
        choice = {enabled, explicit_choice, explicit_choice ? "enablement override" : "enablement default"};
        if (!entry.manifest->dependencies.empty()) {
            if (pending.empty()) pending.reserve(catalog.Entries().size());
            pending.emplace_back(&*entry.manifest, &choice);
            enabled_parent |= enabled;
        }
        disabled |= !enabled;
        if (explicit_choice && !enabled) blocked.insert(id);
    }
    if (!enabled_parent || !disabled) return decisions;

    // Propagate vetoes first, so a parent cannot repeatedly re-enable a
    // dependency whose own provider has been disabled.
    if (!blocked.empty()) {
        std::map<std::string_view, std::vector<std::string_view>> dependents;
        for (const auto& entry : catalog.Entries()) {
            if (!entry.manifest) continue;
            for (const auto& dependency : entry.manifest->dependencies) {
                if (!dependency.optional) dependents[dependency.id].push_back(entry.Id());
            }
        }
        std::vector<std::string_view> vetoes(blocked.begin(), blocked.end());
        while (!vetoes.empty()) {
            const auto id = vetoes.back();
            vetoes.pop_back();
            const auto found = dependents.find(id);
            if (found == dependents.end()) continue;
            for (const auto parent : found->second) {
                if (blocked.insert(parent).second) vetoes.push_back(parent);
            }
        }
    }

    // Enablement is based on manifests. Package validity and compatibility
    // belong to the load plan, not to the user's dependency choices.
    bool changed = true;
    while (changed && !pending.empty()) {
        changed = false;
        std::size_t deferred{};
        for (const auto [manifest, choice] : pending) {
            auto& decision = *choice;
            if (!decision.enabled) {
                if (!blocked.contains(manifest->id)) pending[deferred++] = {manifest, choice};
                continue;
            }
            // A direct veto terminates the manifest at its original position.
            // An indirect one blocks the whole consumer to avoid an endless
            // disable / re-enable loop when processing the next pass.
            const std::string* veto{};
            if (blocked.contains(manifest->id)) {
                bool direct{};
                for (const auto& dependency : manifest->dependencies) {
                    if (dependency.optional || !blocked.contains(dependency.id)) continue;
                    const auto configured = state_.plugins.find(dependency.id);
                    if (configured != state_.plugins.end() && !configured->second) {
                        veto = &dependency.id;
                        direct = true;
                        break;
                    }
                    if (!veto) veto = &dependency.id;
                }
                if (veto) {
                    decision.enabled = false;
                    decision.reason = "disabled because dependency " + *veto + " is disabled";
                    if (!direct) continue;
                }
            }
            if (state_.default_enabled) continue;
            for (const auto& dependency : manifest->dependencies) {
                if (&dependency.id == veto) break;
                if (dependency.optional) continue;
                const auto dependency_decision = decisions.find(dependency.id);
                if (dependency_decision == decisions.end()) continue;
                if (!dependency_decision->second.enabled && !blocked.contains(dependency.id)) {
                    dependency_decision->second.enabled = true;
                    dependency_decision->second.reason = "enabled as dependency of " + manifest->id;
                    changed = true;
                }
            }
        }
        pending.resize(deferred);
    }
    return decisions;
}

ABC_NAMESPACE_END
