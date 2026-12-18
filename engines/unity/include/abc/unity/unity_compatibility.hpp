#pragma once
#include <abc/engine_compatibility.hpp>
#include <string>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace unity {
using UnityCompatibilityLevel = CompatibilityLevel;
using UnityFeatureSnapshot = EngineFeatureSnapshot;
using UnityCompatibilitySnapshot = EngineCompatibilitySnapshot;

struct UnityProfileMethodStatus {
    std::string id;
    bool bound{};
    std::string how;
    bool attempted{true};
};
struct UnityProfileDocumentStatus {
    bool loaded{};
    std::string build_id;
    std::string game;
    std::string assembly;
    std::string source;
    std::string hash;
    std::string error;
    std::vector<UnityProfileMethodStatus> methods;
};
[[nodiscard]] UnityCompatibilitySnapshot BuildUnityCompatibilitySnapshot(
    const UnityProfileDocumentStatus& document,
    std::vector<abc::AvailableServiceVersion> services = {});
}
ABC_NAMESPACE_END
