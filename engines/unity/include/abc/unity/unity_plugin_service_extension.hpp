#pragma once

#include <abc/plugin_service_extension.hpp>
#include <abc/brand_abi_aliases.hpp>

#include <memory>

ABC_NAMESPACE_BEGIN
namespace unity {
// Called only after the scoped service validates an active native hook lease.
// The host supplies its own observed-Game-domain runtime admission boundary.
struct UnityPluginExtensionOptions {
    abi::StatusV1 (*invoke_method_hook_runtime)(abi::Il2CppCallbackV2, void*) noexcept{};
};
[[nodiscard]] std::shared_ptr<abc::IPluginServiceExtension> CreateUnityPluginServiceExtension(
    UnityPluginExtensionOptions options = {});
}
ABC_NAMESPACE_END
