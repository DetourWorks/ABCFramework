#pragma once

#include "../../font_pixels.hpp"
#include <d3d11.h>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <new>
#include <wrl/client.h>

ABC_NAMESPACE_BEGIN
namespace render::detail {

inline constexpr UINT kFontStripPixels = (1024 * 1024) / sizeof(unsigned int);

inline bool AllocateFontTexture(ID3D11Device& device, UINT width, UINT height,
    Microsoft::WRL::ComPtr<ID3D11Texture2D>& texture,
    const D3D11_SUBRESOURCE_DATA* initial = nullptr) noexcept {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    // On large atlases a private DX11 resource can retain a driver staging
    // image across restarts. No shared handle is obtained or exported.
    if (static_cast<std::uint64_t>(width) * height * 4 >= 128ULL * 1024 * 1024) {
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        if (SUCCEEDED(device.CreateTexture2D(&desc, initial, &texture))) return true;
        desc.MiscFlags = 0;
    }
    return SUCCEEDED(device.CreateTexture2D(&desc, initial, &texture));
}

inline UINT UploadFontStrip(ID3D11DeviceContext& context, ID3D11Texture2D& texture,
    const unsigned char* alpha, unsigned int* strip, UINT width, UINT height, UINT first) noexcept {
    const UINT end = (std::min)(height, first + kFontStripPixels / width);
    const D3D11_BOX region{0, first, 0, width, end, 1};
    ExpandFontPixels(strip, alpha + first * width, (end - first) * width);
    context.UpdateSubresource(&texture, 0, &region, strip, width * 4, 0);
    return end;
}

inline bool UploadHostFontAtlas(ID3D11Device& device, ID3D11DeviceContext& context,
    ImFontAtlas& atlas, Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& view) noexcept {
    if (!atlas.TexPixelsAlpha8 && !atlas.TexPixelsRGBA32) return false;
    const auto width = static_cast<UINT>(atlas.TexWidth);
    const auto height = static_cast<UINT>(atlas.TexHeight);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    const D3D11_SUBRESOURCE_DATA initial{atlas.TexPixelsRGBA32, width * 4, 0};
    if (!AllocateFontTexture(device, width, height, texture, atlas.TexPixelsRGBA32 ? &initial : nullptr))
        return false;
    if (!atlas.TexPixelsRGBA32) {
        std::unique_ptr<unsigned int[]> strip(new (std::nothrow) unsigned int[kFontStripPixels]);
        if (!strip) return false;
        for (UINT row = 0; row < height;) {
            row = UploadFontStrip(context, *texture.Get(),
                atlas.TexPixelsAlpha8, strip.get(), width, height, row);
        }
    }
    if (FAILED(device.CreateShaderResourceView(texture.Get(), nullptr, &view))) return false;
    atlas.SetTexID(reinterpret_cast<ImTextureID>(view.Get()));
    return true;
}

}  // namespace render::detail
ABC_NAMESPACE_END
