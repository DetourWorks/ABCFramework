#pragma once
#include "abc/plugin_compatibility.hpp"

#include <abc/brand_abi_aliases.hpp>
#include <abc/hook_manager.hpp>
#include <abc/plugin_capability_policy.hpp>
#include <abc/plugin_scope.hpp>
#include <abc/structured_logger.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN

class ScopedPlatformServices;
class IPluginModuleLoader;

enum class PluginExtensionRevokePhase : std::uint8_t { PreStop, Final };

// Internal, host-owned context. Native plugin DLLs never see this C++ object.
// Each extension retains a copy until its generation is unloaded or quarantined.
struct PluginExtensionOwner final {
    std::shared_ptr<PluginScope> scope;
    const PluginCapabilityGrant* capabilities{};
    ScopedPlatformServices* platform{};
    std::shared_ptr<HookManager> hooks;
    std::string plugin_id;
    std::uint64_t generation{};
    std::filesystem::path package_directory;
    std::filesystem::path profile_package_directory;
    std::function<PluginScope::CallbackLease()> acquire_callback;
    // Installs the host scope/generation/domain state around a native callback.
    // Extension ABI boundaries remain responsible for catching exceptions.
    std::function<void(LogThreadDomain, bool, const std::function<void()>&)> invoke_callback;
    std::function<void(std::uint32_t, std::string)> log;
    std::function<bool()> state_io_forbidden;
    std::function<LogThreadDomain()> thread_domain;
    std::function<bool()> is_valid;
};

struct PluginExtensionServiceView final {
    std::string id; // Native, complete service ID, including its brand prefix.
    std::uint32_t version{};
    bool published{};
    // Scoped SDK services belong in plugin diagnostics, not in the adapter registry.
    bool plugin_only{};
};

class IPluginServiceExtension {
public:
    virtual ~IPluginServiceExtension() = default;
    virtual void RegisterCapabilities(PluginCapabilityPolicyBuilder&) const {}
    virtual std::shared_ptr<void> CreatePluginContext(const PluginExtensionOwner&) = 0;
    // NOT_FOUND means unhandled; other statuses are authoritative. The common
    // host validates the native prefix and grant before dispatching a suffix.
    virtual abi::StatusV1 QueryService(void* context, std::string_view service_suffix,
        std::uint32_t minimum_version, const void** table) noexcept = 0;
    virtual bool RevokeScope(void*, std::chrono::steady_clock::time_point,
        PluginExtensionRevokePhase) noexcept { return true; }
    virtual std::uint64_t Revision() const noexcept { return 0; }
    virtual std::vector<PluginExtensionServiceView> Services() const { return {}; }
    // Product-specific resource keys retained in the existing diagnostics JSON.
    virtual std::string_view ResourceDiagnosticName(PluginResourceKind) const noexcept { return {}; }
    // Internal providers such as the host WebServer are never returned through
    // the native SDK query. Product registries remain behind this boundary.
    virtual const void* RawProvider(std::string_view, std::uint32_t) const noexcept { return nullptr; }
};

struct PluginHostOptions final {
    std::vector<std::shared_ptr<IPluginServiceExtension>> extensions;
    std::shared_ptr<IPluginModuleLoader> module_loader;
    bool manual_mapping{};
    bool atomic_shadow_publish{true};
    PluginLoadPolicy load_policy;
    // Hosts with a background cache sweeper skip synchronous maintenance.
    bool reclaim_cache_on_startup{true};
};

ABC_NAMESPACE_END
