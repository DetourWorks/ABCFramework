#include <abc/render/dx11/ui_resource_backend.hpp>

ABC_NAMESPACE_BEGIN
namespace render::dx11 {

// Creates an immutable texture directly from the decoded pixels. There is
// no staging resource to account for, no copy to record and no fence to
// wait on before the view can be drawn with.
bool CreateTexture(ID3D11Device* device, Texture& entry,
    const UiTextureRequest& request) noexcept {
    return CreateRgbaTexture(device, entry, request.width, request.height, request.encoded_bytes.data());
}

bool CreateRgbaTexture(ID3D11Device* device, Texture& entry,
    const std::uint32_t width, const std::uint32_t height, const void* rgba) noexcept {
    if (device == nullptr) return false;
    D3D11_TEXTURE2D_DESC description{};
    description.Width = width;
    description.Height = height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_IMMUTABLE;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = rgba;
    data.SysMemPitch = width * 4U;
    if (FAILED(device->CreateTexture2D(
            &description, &data, entry.texture.ReleaseAndGetAddressOf()))) {
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipLevels = 1;
    if (FAILED(device->CreateShaderResourceView(
            entry.texture.Get(), &view,
            entry.view.ReleaseAndGetAddressOf()))) {
        entry.texture.Reset();
        return false;
    }
    return true;
}

} // namespace render::dx11
ABC_NAMESPACE_END
