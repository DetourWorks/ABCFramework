#include <abc/unity/unity_plugin_capabilities.hpp>
#include <array>
#include <utility>
ABC_NAMESPACE_BEGIN
namespace unity {
void RegisterUnityPluginCapabilities(PluginCapabilityPolicyBuilder& builder) {
    constexpr std::array capabilities{"unity-il2cpp", "unity-metadata", "unity-overlay", "unity-dump"};
    for (const auto* capability : capabilities) builder.AddCapability(capability);
    constexpr std::array mappings{
        std::pair{"unity.il2cpp", "unity-il2cpp"},
        std::pair{"game-lifecycle", "unity-il2cpp"},
        std::pair{"unity.metadata", "unity-metadata"},
        std::pair{"unity.method-hook", "interop-hook"},
        std::pair{"unity.overlay", "unity-overlay"},
        std::pair{"unity.dump", "unity-dump"}};
    for (const auto& [service, capability] : mappings) builder.MapService(service, capability);
}
}
ABC_NAMESPACE_END
