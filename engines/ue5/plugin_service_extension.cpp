#include <abc/ue5/plugin_service_extension.hpp>
#include <abc/ue5/plugin_capabilities.hpp>
#include <abc/ue/plugin_service_extension_detail.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5 {
namespace {

struct Ue5ExtensionTraits final {
    using AhudService = abi::Ue5AhudServiceV1;
    using AhudFrame = abi::Ue5AhudFrameV1;
    using AhudDrawCallback = abi::Ue5AhudDrawCallbackV1;
    static constexpr const char* kAhudServiceId = abi::kUE5_AHUD_SERVICE_V1_ID;
    static constexpr std::uint32_t kAhudServiceVersion = abi::kUE5_AHUD_SERVICE_V1_VERSION;
    static constexpr std::string_view kAhudServiceSuffix = "ue5.ahud";
    static constexpr const char* kAhudResourceName = "ue5.ahud.draw";
    static constexpr bool kEnableModsProxy = true;
};

using Core = ue::detail::UePluginServiceExtensionCore<Ue5ExtensionTraits>;

}  // namespace

void Ue5PluginServiceExtension::RegisterCapabilities(abc::PluginCapabilityPolicyBuilder& builder) const {
    RegisterUe5PluginCapabilities(builder);
}

std::shared_ptr<void> Ue5PluginServiceExtension::CreatePluginContext(const abc::PluginExtensionOwner& owner) {
    return Core::CreatePluginContext(owner);
}

abc::abi::StatusV1 Ue5PluginServiceExtension::QueryService(
    void* user, std::string_view suffix, std::uint32_t minimum_version, const void** table) noexcept {
    return Core::QueryService(user, suffix, minimum_version, table);
}

std::uint64_t Ue5PluginServiceExtension::Revision() const noexcept {
    return Core::Revision();
}

std::vector<abc::PluginExtensionServiceView> Ue5PluginServiceExtension::Services() const {
    return Core::Services();
}

const void* Ue5PluginServiceExtension::RawProvider(
    std::string_view id, std::uint32_t minimum_version) const noexcept {
    return Core::RawProvider(id, minimum_version);
}

}  // namespace ue5
ABC_NAMESPACE_END
