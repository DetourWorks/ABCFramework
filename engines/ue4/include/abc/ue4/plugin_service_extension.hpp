#pragma once

#include <abc/plugin_service_extension.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {

class Ue4PluginServiceExtension : public IPluginServiceExtension {
public:
    void RegisterCapabilities(PluginCapabilityPolicyBuilder&) const override;
    std::shared_ptr<void> CreatePluginContext(const PluginExtensionOwner&) override;
    abi::StatusV1 QueryService(void*, std::string_view, std::uint32_t,
        const void**) noexcept override;
    std::uint64_t Revision() const noexcept override;
    std::vector<PluginExtensionServiceView> Services() const override;
    const void* RawProvider(std::string_view, std::uint32_t) const noexcept override;
};

}  // namespace ue4
ABC_NAMESPACE_END
