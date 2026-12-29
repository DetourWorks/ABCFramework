#pragma once

#include <abc/plugin_ui_contracts.hpp>
#include <abc/render/dx11/render_state.hpp>
#include <memory>

ABC_NAMESPACE_BEGIN
namespace render {
struct EmbeddedState;
namespace dx11 {

struct Texture final {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
};

[[nodiscard]] bool CreateRgbaTexture(ID3D11Device* device, Texture& entry,
    std::uint32_t width, std::uint32_t height, const void* rgba) noexcept;

[[nodiscard]] bool CreateTexture(ID3D11Device* device, Texture& entry,
    const UiTextureRequest& request) noexcept;

[[nodiscard]] std::shared_ptr<UiResourceRenderBackend>
CreateDx11UiResourceRenderBackend(EmbeddedState& state, RenderState& native) noexcept;

} // namespace dx11
} // namespace render
ABC_NAMESPACE_END
