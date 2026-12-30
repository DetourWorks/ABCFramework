#include <abc/ue4/plugin_capabilities.hpp>

#include <array>

ABC_NAMESPACE_BEGIN
namespace ue4 {

void RegisterUe4PluginCapabilities(PluginCapabilityPolicyBuilder& builder) {
    constexpr auto capabilities = std::to_array<const char*>({
        "entity-esp", "ue4-build", "ue4-ahud", "ue4-names",
        "ue4-objects", "ue4-world", "ue4-streaming-source", "ue4-assets"});
    for (const auto* capability : capabilities) builder.AddCapability(capability);
    struct Mapping { const char* service; const char* capability; };
    constexpr auto mappings = std::to_array<Mapping>({
        {"ue4.build", "ue4-build"}, {"ue4.ahud", "ue4-ahud"},
        {"ue4.framework", "game-events"}, {"ue4.process-event", "game-events"},
        {"ue4.names", "ue4-names"}, {"ue4.objects", "ue4-objects"},
        {"ue4.world", "ue4-world"}, {"ue4.streaming-source", "ue4-streaming-source"},
        {"ue4.assets", "ue4-assets"}});
    for (const auto& mapping : mappings) builder.MapService(mapping.service, mapping.capability);
}

}  // namespace ue4
ABC_NAMESPACE_END
