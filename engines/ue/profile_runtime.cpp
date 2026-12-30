#include <abc/ue/profile_runtime.hpp>

#include <abc/path_utf8.hpp>
#include <abc/ue/compatibility.hpp>
#include <abc/ue/process_event.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <string>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace ue {
namespace {

std::filesystem::path ModulePath(HMODULE module) {
    if (module == nullptr) return {};
    std::wstring buffer(32768, L'\0');
    const DWORD length =
        GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) return {};
    buffer.resize(length);
    return buffer;
}

std::string_view ResolutionStateName(ProfileResolutionState state) noexcept {
    switch (state) {
    case ProfileResolutionState::NoProfile: return "no-profile";
    case ProfileResolutionState::ProfileLoaded: return "profile-loaded";
    case ProfileResolutionState::Degraded: return "degraded";
    case ProfileResolutionState::Ready: return "ready";
    }
    return "unknown";
}

std::string_view SymbolStateName(SymbolResolutionState state) noexcept {
    switch (state) {
    case SymbolResolutionState::Unavailable: return "unavailable";
    case SymbolResolutionState::Resolved: return "resolved";
    case SymbolResolutionState::ModuleMissing: return "module-missing";
    case SymbolResolutionState::SectionMissing: return "section-missing";
    case SymbolResolutionState::PatternInvalid: return "pattern-invalid";
    case SymbolResolutionState::NotFound: return "not-found";
    case SymbolResolutionState::Ambiguous: return "ambiguous";
    case SymbolResolutionState::AddressResolutionFailed: return "address-failed";
    case SymbolResolutionState::ValidationFailed: return "validation-failed";
    }
    return "unknown";
}

std::vector<std::string> DefaultRequiredFeatures(const UeGenerationTraits& traits) {
    return {
        std::string(traits.framework_feature),
        std::string(traits.world_feature),
        std::string(traits.names_feature),
        std::string(traits.objects_feature),
        std::string(traits.actors_feature),
    };
}

}  // namespace

UeProfileRuntime::UeProfileRuntime(UeProfileRuntimeOptions options)
    : options_(std::move(options)),
      required_features_(options_.required_features.empty()
          ? DefaultRequiredFeatures(options_.traits)
          : options_.required_features),
      memory_(std::make_shared<LiveSymbolMemory>(options_.memory_services, options_.hooks)) {}

std::filesystem::path UeProfileRuntime::ResolvePath(const std::filesystem::path& path) const {
    if (path.empty()) return {};
    return path.is_absolute() ? path : options_.runtime_root / path;
}

FeatureLayoutValidatorRegistry UeProfileRuntime::Validators() const {
    auto registry = UeFeatureLayoutValidators(options_.engine_policy, options_.traits);
    if (options_.register_extra_validators) {
        options_.register_extra_validators(registry);
    }
    return registry;
}

bool UeProfileRuntime::Refresh(std::stop_token stop) {
    const std::string game = options_.game_id;
    const auto game_path = ModulePath(options_.game_module);

    std::string fingerprint_error;
    std::optional<BuildFingerprint> fingerprint;
    if (!game_path.empty()) {
        fingerprint = FingerprintPeFile(game_path, game, &fingerprint_error);
    }
    if (!fingerprint) {
        BuildFingerprint fallback;
        fallback.game = game;
        fallback.id = game.empty() ? std::string("unknown") : (game + "-unknown");
        fallback.module = !game_path.empty()
            ? game_path.filename().wstring()
            : options_.default_module_name;
        fingerprint = std::move(fallback);
    }

    BuildProfileCatalog catalog;
    const auto catalog_snapshot = catalog.ScanLayered({
        {ResolvePath(options_.local_profile_directory), "local", 300, true},
        {ResolvePath(options_.managed_profile_directory), "managed", 200, true},
        {ResolvePath(options_.profile_directory), "bundled", 100, true},
    });

    std::optional<BuildProfile> selected;
    for (const auto& candidate : catalog_snapshot.profiles) {
        if (game.empty() || candidate.game == game) {
            selected = candidate;
            break;
        }
    }

    std::vector<ProfileDiagnostic> diagnostics = catalog_snapshot.diagnostics;
    if (!fingerprint_error.empty()) {
        diagnostics.push_back({game_path, "fingerprint", std::move(fingerprint_error)});
    }
    if (selected) {
        std::string layout_error;
        if (!SelectProfileLayout(*selected, *memory_, layout_error)) {
            diagnostics.push_back({selected->source, "layoutCandidates", std::move(layout_error)});
            selected.reset();
        }
    }

    SymbolResolver resolver(
        memory_, SymbolValidatorRegistry{}, SymbolResolverOptions{}, Validators());
    auto resolution = resolver.Resolve(*fingerprint, selected ? &*selected : nullptr, stop);

    std::scoped_lock lock(mutex_);
    snapshot_.fingerprint = std::move(fingerprint);
    snapshot_.profile = std::move(selected);
    snapshot_.resolution = std::move(resolution);
    snapshot_.diagnostics = std::move(diagnostics);
    return snapshot_.profile.has_value();
}

bool UeProfileRuntime::RevalidateDeferred() {
    std::optional<BuildProfile> profile;
    ProfileResolutionSnapshot resolution;
    {
        std::scoped_lock lock(mutex_);
        if (!snapshot_.profile) return false;
        profile = snapshot_.profile;
        resolution = snapshot_.resolution;
    }

    SymbolResolver resolver(
        memory_, SymbolValidatorRegistry{}, SymbolResolverOptions{}, Validators());
    if (!resolver.RevalidateDeferredCandidates(*profile, resolution)) {
        return false;
    }
    std::scoped_lock lock(mutex_);
    snapshot_.resolution = std::move(resolution);
    return true;
}

UeProfileRuntimeSnapshot UeProfileRuntime::Snapshot() const {
    std::scoped_lock lock(mutex_);
    return snapshot_;
}

EngineCompatibilitySnapshot UeProfileRuntime::CompatibilitySnapshot(
    std::vector<AvailableServiceVersion> services) const {
    const auto current = Snapshot();
    std::vector<std::string_view> required_views;
    required_views.reserve(required_features_.size());
    for (const auto& feature : required_features_) required_views.push_back(feature);
    return BuildCompatibilitySnapshot(
        current.fingerprint, current.profile, current.resolution, std::move(services),
        required_views);
}

std::string UeProfileRuntime::DiagnosticsJson() const {
    const auto current = Snapshot();
    nlohmann::json document{
        {"schemaVersion", 1},
        {"game", options_.game_id},
        {"engine", options_.traits.prefix},
        {"state", ResolutionStateName(current.resolution.state)},
        {"buildId", current.resolution.build_id},
        {"profileHash", current.resolution.profile_hash},
        {"profileSource", current.profile ? PathToUtf8(current.profile->source) : std::string{}},
        {"profileChannel", current.profile ? current.profile->source_channel : std::string{}},
        {"durationMicros", current.resolution.duration.count()},
    };

    nlohmann::json symbols = nlohmann::json::object();
    for (const auto& [id, symbol] : current.resolution.symbols) {
        symbols[id] = {
            {"state", SymbolStateName(symbol.state)},
            {"available", symbol.Available()},
            {"address", symbol.address},
            {"rva", symbol.rva},
            {"candidates", symbol.candidate_count},
            {"diagnostics", symbol.diagnostics},
        };
    }
    document["symbols"] = std::move(symbols);

    nlohmann::json features = nlohmann::json::object();
    for (const auto& [id, feature] : current.resolution.features) {
        features[id] = {
            {"available", feature.available},
            {"deferredValidation", feature.deferred_validation},
            {"missingSymbols", feature.missing_symbols},
            {"unavailableDependencies", feature.unavailable_dependencies},
            {"diagnostics", feature.validation_diagnostics},
        };
    }
    document["features"] = std::move(features);

    nlohmann::json diag_list = nlohmann::json::array();
    for (const auto& diagnostic : current.diagnostics) {
        diag_list.push_back({
            {"source", PathToUtf8(diagnostic.source)},
            {"path", diagnostic.path},
            {"message", diagnostic.message},
        });
    }
    document["diagnostics"] = std::move(diag_list);
    return document.dump();
}

std::string UeProfileRuntime::ExecuteReflectionQuery(std::string_view request) const {
    const auto current = Snapshot();
    if (!current.profile) {
        return "{\"ok\":false,\"error\":\"no active UE profile\"}";
    }
    UeReflectionQueryContext context{
        *current.profile, current.resolution, *memory_, options_.reflection_options, &options_.traits};
    return ExecuteUeReflectionQuery(context, request);
}

}  // namespace ue
ABC_NAMESPACE_END
