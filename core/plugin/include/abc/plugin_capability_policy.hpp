#pragma once

#include <abc/brand_config.hpp>
#include <abc/plugin_manifest.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN

enum class PluginCapabilityAuditCode : std::uint8_t {
    UnknownCapability,
    InferredFromRequiredService,
    RequiredServiceMissingCapability,
    RequiredServiceMissingMapping,
};

struct PluginCapabilityAudit {
    PluginCapabilityAuditCode code{PluginCapabilityAuditCode::UnknownCapability};
    std::string capability;
    std::string service;
};

struct PluginServiceAuthorization {
    bool allowed{};
    std::string_view required_capability;
};

class PluginCapabilityPolicy final {
public:
    [[nodiscard]] bool IsKnownCapability(std::string_view capability) const noexcept;
    [[nodiscard]] std::string_view RequiredCapability(std::string_view service_id) const noexcept;

private:
    friend class PluginCapabilityPolicyBuilder;
    std::vector<std::string> capabilities_;
    std::map<std::string, std::string, std::less<>> services_;
};

// The initial policy contains only common services. Product extensions add
// their own grants and can override a common service's capability requirement.
class PluginCapabilityPolicyBuilder final {
public:
    PluginCapabilityPolicyBuilder();
    PluginCapabilityPolicyBuilder& AddCapability(std::string capability);
    PluginCapabilityPolicyBuilder& MapService(std::string service_suffix, std::string capability);
    [[nodiscard]] std::shared_ptr<const PluginCapabilityPolicy> Build() const;

private:
    PluginCapabilityPolicy policy_;
};

class PluginCapabilityGrant final {
public:
    [[nodiscard]] bool IsEnforceable() const noexcept { return enforceable_; }
    [[nodiscard]] bool EnforcesRawMemoryCapabilities() const noexcept { return true; }
    [[nodiscard]] bool HasCapability(std::string_view capability) const noexcept;
    [[nodiscard]] const std::vector<std::string>& Capabilities() const noexcept { return capabilities_; }
    [[nodiscard]] PluginServiceAuthorization AuthorizeService(std::string_view service_id) const noexcept;
    [[nodiscard]] PluginServiceAuthorization AuthorizeRawMemory(std::string_view capability) const noexcept;
    [[nodiscard]] PluginServiceAuthorization AuthorizeCapability(std::string_view capability) const noexcept;
    [[nodiscard]] const std::vector<PluginCapabilityAudit>& Audits() const noexcept { return audits_; }

private:
    friend PluginCapabilityGrant ResolvePluginCapabilityGrant(
        const PluginManifest*, std::shared_ptr<const PluginCapabilityPolicy>);
    bool enforceable_{true};
    std::vector<std::string> capabilities_;
    std::vector<PluginCapabilityAudit> audits_;
    std::shared_ptr<const PluginCapabilityPolicy> policy_;
};

[[nodiscard]] PluginCapabilityGrant ResolvePluginCapabilityGrant(
    const PluginManifest* manifest, std::shared_ptr<const PluginCapabilityPolicy> policy);
ABC_NAMESPACE_END
