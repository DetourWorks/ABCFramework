#pragma once

#include <abc/plugin_ui_contracts.hpp>
#include <memory>

struct ID3D11Device;
struct ImGuiContext;

ABC_NAMESPACE_BEGIN

// Plugin textures for the standalone platform window. The embedded overlay
// publishes its own backend. Textures only: plugin fonts keep their existing behaviour.
// The backend draws with the window's own device and ImGui context and must be
// withdrawn from PluginManager before either is destroyed.
[[nodiscard]] std::shared_ptr<UiResourceRenderBackend>
CreateStandaloneUiResourceRenderBackend(ID3D11Device* device, ImGuiContext* context) noexcept;

namespace product {
class UiResourceRenderBackend;
[[nodiscard]] std::shared_ptr<UiResourceRenderBackend>
CreateStandaloneUiResourceRenderBackend(ID3D11Device* device, ImGuiContext* context) noexcept;
}  // namespace product

ABC_NAMESPACE_END
