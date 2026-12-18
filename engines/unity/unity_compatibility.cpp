#include <abc/unity/unity_compatibility.hpp>
#include <utility>
ABC_NAMESPACE_BEGIN
namespace unity {
UnityCompatibilitySnapshot BuildUnityCompatibilitySnapshot(
    const UnityProfileDocumentStatus& document, std::vector<abc::AvailableServiceVersion> services) {
    UnityCompatibilitySnapshot result;
    result.services = std::move(services);
    result.game_id = document.game;
    result.build_id = document.build_id;
    result.profile_source = document.source;
    result.profile_hash = document.hash;
    if (!document.loaded) {
        result.level = UnityCompatibilityLevel::Unknown;
        result.reason = document.error.empty() ? "no Unity profile document is present" : document.error;
        return result;
    }
    result.features.reserve(document.methods.size());
    std::size_t attempted = 0, bound = 0;
    for (const auto& method : document.methods) {
        result.features.push_back({method.id, method.bound, method.bound, method.how, method.attempted});
        if (method.attempted) { ++attempted; if (method.bound) ++bound; }
    }
    if (result.features.empty()) {
        result.level = UnityCompatibilityLevel::CoreOnly;
        result.reason = "the Unity profile declares no methods";
    } else if (attempted == 0) {
        result.level = UnityCompatibilityLevel::Unknown;
        result.reason = "the Unity profile loaded without an attempted binding";
    } else if (bound == attempted) {
        result.level = UnityCompatibilityLevel::Supported;
        result.reason = "every attempted Unity profile binding is verified";
    } else if (bound != 0) {
        result.level = UnityCompatibilityLevel::Partial;
        result.reason = "some attempted Unity profile bindings failed";
    } else {
        result.level = UnityCompatibilityLevel::CoreOnly;
        result.reason = "the Unity profile loaded without a bound method";
    }
    return result;
}

}
ABC_NAMESPACE_END
