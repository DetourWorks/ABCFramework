#include <abc/ue5/compatibility.hpp>
#include <abc/path_utf8.hpp>
#include <algorithm>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace ue5 {
namespace {
bool HasCompleteRequiredFeatures(const std::vector<EngineFeatureSnapshot>& features, std::span<const std::string_view> required_features) noexcept {
    return std::ranges::all_of(required_features, [&](std::string_view id) {
        const auto found = std::ranges::find(features, id, &EngineFeatureSnapshot::id);
        return found != features.end() && found->available && found->validated;
    });
}

std::string Join(const std::vector<std::string>& values, std::string_view separator) {
    std::string result;
    for (const auto& value : values) {
        if (!result.empty()) result.append(separator);
        result += value;
    }
    return result;
}

} // namespace

void NormalizeCompatibilitySnapshot(EngineCompatibilitySnapshot& value, std::span<const std::string_view> required_features) noexcept {
    bool any_available = false;
    bool all_validated = true;
    for (const auto& feature : value.features) {
        any_available = any_available || feature.available;
        all_validated = all_validated && feature.available && feature.validated;
    }
    if (value.level == CompatibilityLevel::Supported &&
        (!all_validated || !HasCompleteRequiredFeatures(value.features, required_features)))
        value.level = any_available ? CompatibilityLevel::Partial : CompatibilityLevel::CoreOnly;
    if (value.level == CompatibilityLevel::Partial && !any_available)
        value.level = CompatibilityLevel::CoreOnly;
}

EngineCompatibilitySnapshot BuildCompatibilitySnapshot(
    std::optional<BuildFingerprint> fingerprint,
    std::optional<BuildProfile> profile,
    std::optional<ProfileResolutionSnapshot> resolution,
    std::vector<AvailableServiceVersion> services,
    std::span<const std::string_view> required_features) {
    EngineCompatibilitySnapshot result;
    result.services = std::move(services);
    if (fingerprint) {
        result.game_id = fingerprint->game;
        result.build_id = fingerprint->id;
    }
    if (profile) {
        result.profile_source = profile->source.empty()
            ? profile->source_channel : PathToUtf8(profile->source);
        result.profile_hash = profile->source_hash;
        if (result.game_id.empty()) result.game_id = profile->game;
    }
    if (!resolution) {
        result.level = profile ? CompatibilityLevel::CoreOnly : CompatibilityLevel::Unknown;
        result.reason = profile ? "profile has not been resolved" : "no build profile is available";
        return result;
    }
    result.features.reserve(resolution->features.size());
    bool any_available = false;
    bool all_available = true;
    for (const auto& [id, feature] : resolution->features) {
        if (profile && profile->optional_features.contains(id)) continue;
        EngineFeatureSnapshot item;
        item.id = id;
        item.available = feature.available;
        item.validated = feature.available;
        item.reason = feature.available ? "resolved" :
            (feature.missing_symbols.empty() ? "required symbols are unavailable" :
                "missing symbols: " + Join(feature.missing_symbols, ", "));
        any_available = any_available || item.available;
        all_available = all_available && item.available;
        result.features.push_back(std::move(item));
    }
    switch (resolution->state) {
    case ProfileResolutionState::Ready: {
        const bool required_features_complete = HasCompleteRequiredFeatures(result.features, required_features);
        if (all_available && required_features_complete) {
            result.level = CompatibilityLevel::Supported;
            result.reason = "all published features resolved";
        } else if (any_available) {
            result.level = CompatibilityLevel::Partial;
            result.reason = !required_features_complete
                ? "the required Phase 10 feature set is incomplete" : "some published features are unavailable";
        } else {
            result.level = CompatibilityLevel::CoreOnly;
            result.reason = "profile resolved without an available feature";
        }
        break;
    }
    case ProfileResolutionState::ProfileLoaded:
    case ProfileResolutionState::Degraded:
        result.level = any_available ? CompatibilityLevel::Partial : CompatibilityLevel::CoreOnly;
        result.reason = resolution->state == ProfileResolutionState::Degraded
            ? "profile resolution is degraded" : "profile matched but full readiness is not established";
        break;
    case ProfileResolutionState::NoProfile:
        result.level = CompatibilityLevel::CoreOnly;
        result.reason = "the running build is not known";
        break;
    }
    NormalizeCompatibilitySnapshot(result, required_features);
    return result;
}

} // namespace ue5
ABC_NAMESPACE_END
