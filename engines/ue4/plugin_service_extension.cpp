#include <abc/ue4/plugin_service_extension.hpp>
#include <abc/ue4/plugin_capabilities.hpp>
#include <abc/ue/plugin_service_extension_detail.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
namespace {

struct Ue4ExtensionTraits final {
    using AhudService = abi::Ue4AhudServiceV1;
    using AhudFrame = abi::Ue4AhudFrameV1;
    using AhudDrawCallback = abi::Ue4AhudDrawCallbackV1;
    static constexpr const char* kAhudServiceId = abi::kUE4_AHUD_SERVICE_V1_ID;
    static constexpr std::uint32_t kAhudServiceVersion = abi::kUE4_AHUD_SERVICE_V1_VERSION;
    static constexpr std::string_view kAhudServiceSuffix = "ue4.ahud";
    static constexpr const char* kAhudResourceName = "ue4.ahud.draw";
    static constexpr bool kEnableModsProxy = false;
};

using Core = ue::detail::UePluginServiceExtensionCore<Ue4ExtensionTraits>;

}  // namespace

void Ue4PluginServiceExtension::RegisterCapabilities(abc::PluginCapabilityPolicyBuilder& builder) const {
    RegisterUe4PluginCapabilities(builder);
}

std::shared_ptr<void> Ue4PluginServiceExtension::CreatePluginContext(const abc::PluginExtensionOwner& owner) {
    return Core::CreatePluginContext(owner);
}

abc::abi::StatusV1 Ue4PluginServiceExtension::QueryService(
    void* user, std::string_view suffix, std::uint32_t minimum_version, const void** table) noexcept {
    return Core::QueryService(user, suffix, minimum_version, table);
}

std::uint64_t Ue4PluginServiceExtension::Revision() const noexcept {
    return Core::Revision();
}

std::vector<abc::PluginExtensionServiceView> Ue4PluginServiceExtension::Services() const {
    return Core::Services();
}

const void* Ue4PluginServiceExtension::RawProvider(
    std::string_view id, std::uint32_t minimum_version) const noexcept {
    return Core::RawProvider(id, minimum_version);
}

}  // namespace ue4
ABC_NAMESPACE_END
