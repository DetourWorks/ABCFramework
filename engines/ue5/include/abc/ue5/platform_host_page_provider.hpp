#pragma once

#include <abc/ue/platform_host_page_provider.hpp>
#include <abc/ue5/compatibility.hpp>
#include <abc/ue5/profile_runtime.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5 {

using ue::CompatibilityPageLabels;
using ue::CompatibilityPageOptions;

[[nodiscard]] inline std::shared_ptr<IPlatformHostPageProvider> CreateUe5PlatformHostPageProvider(
    CompatibilityPageOptions options) {
    return ue::CreateUePlatformHostPageProvider(std::move(options));
}

[[nodiscard]] inline std::shared_ptr<IPlatformHostPageProvider> CreateUe5RuntimePageProvider(
    std::shared_ptr<UeProfileRuntime> profile_runtime,
    CompatibilityPageOptions options = {}) {
    return ue::CreateUeRuntimePageProvider(std::move(profile_runtime), std::move(options));
}

}  // namespace ue5
ABC_NAMESPACE_END
