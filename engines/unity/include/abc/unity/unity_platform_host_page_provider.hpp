#pragma once
#include <abc/unity/unity_compatibility.hpp>
#include <abc/platform_host_page_provider.hpp>
#include <functional>
#include <memory>

ABC_NAMESPACE_BEGIN
namespace unity {
using UnityCompatibilityProvider = std::function<UnityCompatibilitySnapshot()>;
[[nodiscard]] std::shared_ptr<abc::IPlatformHostPageProvider> CreateUnityPlatformHostPageProvider(
    UnityCompatibilityProvider provider = {});
}
ABC_NAMESPACE_END
