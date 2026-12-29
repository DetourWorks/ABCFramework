#pragma once

#include <abc/ui_resource_registry.hpp>

#include <abc/render/dx12/render_state.hpp>


ABC_NAMESPACE_BEGIN
namespace render::dx12 {

struct Texture {
    Microsoft::WRL::ComPtr<ID3D12Resource> texture;
    Microsoft::WRL::ComPtr<ID3D12Resource> upload;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    std::uint64_t upload_byte_size{};
    std::uint64_t release_fence{};
    std::uint64_t upload_fence{};
    D3D12_RESOURCE_STATES read_state{D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
};

bool EstimateUploadBytes(const abc::UiTextureRequest& request, std::uint64_t& upload_bytes) noexcept;
bool RecordRgbaUpload(ID3D12Device* device, ID3D12GraphicsCommandList* list,
    Texture& entry, const void* data, UINT width, UINT height,
    std::uint64_t maximum_upload_bytes) noexcept;
bool UploadFontTexture(ID3D12Device* device, Texture& entry,
    const unsigned char* alpha, UINT width, UINT height) noexcept;
bool CreateTexture(RenderState& state, Texture& entry, const abc::UiTextureRequest& request,
    std::uint64_t maximum_upload_bytes, std::size_t& pending_upload_count) noexcept;
bool CanReleaseFontAtlas(const RenderState& state, Texture& entry) noexcept;

}  // namespace render::dx12
ABC_NAMESPACE_END
