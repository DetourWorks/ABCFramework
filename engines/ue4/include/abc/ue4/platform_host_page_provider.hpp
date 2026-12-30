#pragma once

#include <abc/ue/platform_host_page_provider.hpp>
#include <abc/ue4/profile_runtime.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {

using ue::CompatibilityPageLabels;
using ue::CompatibilityPageOptions;

[[nodiscard]] inline std::shared_ptr<IPlatformHostPageProvider> CreateUe4PlatformHostPageProvider(
    CompatibilityPageOptions options) {
    return ue::CreateUePlatformHostPageProvider(std::move(options));
}

[[nodiscard]] inline std::shared_ptr<IPlatformHostPageProvider> CreateUe4RuntimePageProvider(
    std::shared_ptr<UeProfileRuntime> profile_runtime,
    CompatibilityPageOptions options = {}) {
    return ue::CreateUeRuntimePageProvider(std::move(profile_runtime), std::move(options));
}

}  // namespace ue4
ABC_NAMESPACE_END
