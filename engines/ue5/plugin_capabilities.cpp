#include <abc/ue5/plugin_capabilities.hpp>

#include <array>

ABC_NAMESPACE_BEGIN
namespace ue5 {

void RegisterUe5PluginCapabilities(PluginCapabilityPolicyBuilder& builder) {
    constexpr auto capabilities = std::to_array<const char*>({
        "entity-esp", "ue5-build", "ue5-ahud", "ue5-names",
        "ue5-objects", "ue5-world", "ue5-streaming-source", "ue5-assets"});
    for (const auto* capability : capabilities) builder.AddCapability(capability);
    struct Mapping { const char* service; const char* capability; };
    constexpr auto mappings = std::to_array<Mapping>({
        {"ue5.build", "ue5-build"}, {"ue5.ahud", "ue5-ahud"},
        {"ue5.framework", "game-events"}, {"ue5.process-event", "game-events"},
        {"ue5.names", "ue5-names"}, {"ue5.objects", "ue5-objects"},
        {"ue5.world", "ue5-world"}, {"ue5.streaming-source", "ue5-streaming-source"},
        {"ue5.assets", "ue5-assets"}});
    for (const auto& mapping : mappings) builder.MapService(mapping.service, mapping.capability);
}

} // namespace ue5
ABC_NAMESPACE_END
