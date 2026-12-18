#include <abc/plugin_capability_policy.hpp>
#include <abc/brand_abi_aliases.hpp>

#include <algorithm>
#include <array>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace {
const std::string kCoreServiceId = ABC_SERVICE_ID("core");
const std::string kServicePrefix = ABC_TEXT(ABC_BRAND_SERVICE_PFX);
constexpr auto kCommonCapabilities = std::to_array<std::string_view>({
    "commands", "configuration", "diagnostics", "ipc", "game-events",
    "interop-hook", "interop-patch", "interop-signature", "memory-read", "memory-write",
    "notifications", "runtime-info", "scheduler", "storage", "input", "ui-font",
    "ui-overlay", "ui-texture", "ui-window", "ui", "json", "websocket", "web",
#if ABC_SDK_HAS_MCP
    "mcp",
#endif
#if ABC_SDK_HAS_MODS
    "mods",
#endif
});
struct CommonMapping { std::string_view suffix; std::string_view capability; };
constexpr auto kCommonServices = std::to_array<CommonMapping>({
    {"plugin-state", "configuration"}, {"config", "configuration"}, {"storage", "storage"},
    {"runtime-info", "runtime-info"}, {"diagnostics", "diagnostics"}, {"scheduler", "scheduler"},
    {"game-lifecycle", "game-events"}, {"ipc", "ipc"}, {"websocket", "websocket"}, {"web", "web"},
    {"commands", "commands"}, {"notifications", "notifications"},
    {"interop.signature", "interop-signature"}, {"interop.hook", "interop-hook"},
    {"interop.patch", "interop-patch"}, {"ui", "ui"}, {"localization", "ui"},
    {"window", "ui-window"}, {"font", "ui-font"}, {"texture", "ui-texture"},
    {"input", "input"}, {"json", "json"}, {"profile", "json"},
#if ABC_SDK_HAS_MCP
    {"mcp", "mcp"},
#endif
#if ABC_SDK_HAS_MODS
    {"mods", "mods"},
#endif
#if ABC_SDK_HAS_GPU_TEXTURE
    {"texture.gpu", "ui-texture"},
#endif
});
}  // namespace

bool PluginCapabilityPolicy::IsKnownCapability(std::string_view capability) const noexcept {
    return std::ranges::find(capabilities_, capability) != capabilities_.end();
}

std::string_view PluginCapabilityPolicy::RequiredCapability(std::string_view service_id) const noexcept {
    if (!service_id.starts_with(kServicePrefix)) return {};
    service_id.remove_prefix(kServicePrefix.size());
    const auto found = services_.find(service_id);
    return found == services_.end() ? std::string_view{} : std::string_view(found->second);
}

PluginCapabilityPolicyBuilder::PluginCapabilityPolicyBuilder() {
    for (const auto capability : kCommonCapabilities) AddCapability(std::string(capability));
    for (const auto& mapping : kCommonServices) MapService(std::string(mapping.suffix), std::string(mapping.capability));
}

PluginCapabilityPolicyBuilder& PluginCapabilityPolicyBuilder::AddCapability(std::string capability) {
    if (!capability.empty() && !policy_.IsKnownCapability(capability))
        policy_.capabilities_.push_back(std::move(capability));
    return *this;
}

PluginCapabilityPolicyBuilder& PluginCapabilityPolicyBuilder::MapService(
    std::string suffix, std::string capability) {
    policy_.services_.insert_or_assign(std::move(suffix), std::move(capability));
    return *this;
}

std::shared_ptr<const PluginCapabilityPolicy> PluginCapabilityPolicyBuilder::Build() const {
    return std::make_shared<const PluginCapabilityPolicy>(policy_);
}

bool PluginCapabilityGrant::HasCapability(std::string_view capability) const noexcept {
    return std::ranges::find(capabilities_, capability) != capabilities_.end();
}

PluginServiceAuthorization PluginCapabilityGrant::AuthorizeService(std::string_view service_id) const noexcept {
    if (service_id == kCoreServiceId) return {true, {}};
    const auto capability = policy_ ? policy_->RequiredCapability(service_id) : std::string_view{};
    if (capability.empty()) return {false, {}};
    return {HasCapability(capability), capability};
}

PluginServiceAuthorization PluginCapabilityGrant::AuthorizeCapability(std::string_view capability) const noexcept {
    return {HasCapability(capability), capability};
}

PluginServiceAuthorization PluginCapabilityGrant::AuthorizeRawMemory(std::string_view capability) const noexcept {
    constexpr std::string_view read = "memory-read", write = "memory-write";
    const auto required = capability == read ? read : capability == write ? write : std::string_view{};
    return required.empty() ? PluginServiceAuthorization{false, {}} : AuthorizeCapability(required);
}

PluginCapabilityGrant ResolvePluginCapabilityGrant(
    const PluginManifest* manifest, std::shared_ptr<const PluginCapabilityPolicy> policy) {
    PluginCapabilityGrant grant;
    grant.policy_ = policy ? std::move(policy) : PluginCapabilityPolicyBuilder{}.Build();
    if (manifest == nullptr || manifest->schema_version != kLatestPluginManifestSchemaVersion) {
        grant.enforceable_ = false;
        return grant;
    }
    for (const auto& capability : manifest->capabilities) {
        if (grant.policy_->IsKnownCapability(capability)) {
            if (!grant.HasCapability(capability)) grant.capabilities_.push_back(capability);
        } else {
            grant.audits_.push_back({PluginCapabilityAuditCode::UnknownCapability, capability, {}});
        }
    }
    for (const auto& service : manifest->services) {
        if (service.optional || service.id == kCoreServiceId) continue;
        const auto capability = grant.policy_->RequiredCapability(service.id);
        if (capability.empty()) {
            grant.enforceable_ = false;
            grant.audits_.push_back({PluginCapabilityAuditCode::RequiredServiceMissingMapping, {}, service.id});
        } else if (!grant.HasCapability(capability)) {
            grant.enforceable_ = false;
            grant.audits_.push_back({PluginCapabilityAuditCode::RequiredServiceMissingCapability, std::string(capability), service.id});
        }
    }
    if (std::ranges::any_of(grant.audits_, [](const auto& audit) {
            return audit.code == PluginCapabilityAuditCode::UnknownCapability;
        })) grant.enforceable_ = false;
    return grant;
}

ABC_NAMESPACE_END
