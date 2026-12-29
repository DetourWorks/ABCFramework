#pragma once

#include <abc/ui_resource_registry.hpp>

ABC_NAMESPACE_BEGIN
namespace product {
namespace detail {

// Existing product backends override methods taking the concrete registry.
// Only those backends require this conversion. Native ABC backends still
// accept any registry implementing the plugin contract.
template<class Backend>
class RegistryBridge : public abc::UiResourceRenderBackend {
    Backend& Target() noexcept { return static_cast<Backend&>(*this); }

    bool ReadTexture(IPluginUiResourceRegistry& resources, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle, std::span<std::uint8_t> output) noexcept final {
        auto* registry = dynamic_cast<UiResourceRegistry*>(&resources);
        return registry && Target().ReadTexture(*registry, scope, handle, output);
    }
    bool PushFont(IPluginUiResourceRegistry& resources, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle) noexcept final {
        auto* registry = dynamic_cast<UiResourceRegistry*>(&resources);
        return registry && Target().PushFont(*registry, scope, handle);
    }
    bool DrawTexture(IPluginUiResourceRegistry& resources, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle, float width, float height, std::uint32_t tint) noexcept final {
        auto* registry = dynamic_cast<UiResourceRegistry*>(&resources);
        return registry && Target().DrawTexture(*registry, scope, handle, width, height, tint);
    }
    bool DrawTextureEx(IPluginUiResourceRegistry& resources, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle, const UiTextureDrawRequest& request) noexcept final {
        auto* registry = dynamic_cast<UiResourceRegistry*>(&resources);
        return registry && Target().DrawTextureEx(*registry, scope, handle, request);
    }
    void PrepareFont(IPluginUiResourceRegistry& resources, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle) noexcept final {
        if (auto* registry = dynamic_cast<UiResourceRegistry*>(&resources))
            Target().PrepareFont(*registry, scope, handle);
    }
    void PrepareTexture(IPluginUiResourceRegistry& resources, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle) noexcept final {
        if (auto* registry = dynamic_cast<UiResourceRegistry*>(&resources))
            Target().PrepareTexture(*registry, scope, handle);
    }
    void CollectGarbage(IPluginUiResourceRegistry& resources) noexcept final {
        if (auto* registry = dynamic_cast<UiResourceRegistry*>(&resources))
            Target().CollectGarbage(*registry);
    }
};

}  // namespace detail

class UiResourceRenderBackend : public detail::RegistryBridge<UiResourceRenderBackend> {
public:
    // Worker ingress. Implementations queue the GPU copy to their Render owner
    // and return scoped, tightly packed pixels without exposing graphics types.
    virtual bool ReadTexture(
        UiResourceRegistry&, const std::shared_ptr<PluginScope>&,
        UiResourceHandle, std::span<std::uint8_t>) noexcept { return false; }

    virtual bool PushFont(
        UiResourceRegistry& registry, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle) noexcept = 0;
    virtual bool DrawTexture(
        UiResourceRegistry& registry, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle, float width, float height, std::uint32_t tint_rgba) noexcept = 0;
    // Draws an already-ready texture at an explicit screen rectangle. Used by
    // the host theme layout, which positions images against the shell viewport
    // instead of the current ImGui cursor.
    virtual bool DrawTextureEx(
        UiResourceRegistry& registry, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle, const UiTextureDrawRequest& request) noexcept = 0;

    // Called before a plugin Draw callback. Font atlas work has to happen
    // before ImGui locks the frame; queued requests without Worker-staged
    // bytes remain queued rather than becoming spuriously ready.
    virtual void PrepareFont(
        UiResourceRegistry& registry, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle) noexcept = 0;

    // Queued textures have already been decoded to RGBA8 by a Worker. The
    // render bridge records the bounded GPU upload before plugin Draw starts,
    // which lets plugins observe a Ready state without having to issue a
    // speculative draw first.
    virtual void PrepareTexture(
        UiResourceRegistry& registry, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle) noexcept = 0;

    // Called once per render frame to release backend objects whose scope
    // lease was revoked without another draw call.
    virtual void CollectGarbage(UiResourceRegistry& registry) noexcept = 0;
};

}  // namespace product
ABC_NAMESPACE_END
