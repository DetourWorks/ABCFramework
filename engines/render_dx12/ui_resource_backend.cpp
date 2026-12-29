#include <abc/render/dx12/ui_resource_backend.hpp>
#include <abc/render/dx12/shared_texture_import.hpp>
#include "../render_common/font_pixels.hpp"

#include <abc/brand_abi_aliases.hpp>
#include <abc/plugin_ui_contracts.hpp>

#include <algorithm>
#include <cstring>
#include <limits>

ABC_NAMESPACE_BEGIN
namespace render::dx12 {

// The cache counts both the texture and its padded upload until the copy completes.
bool EstimateUploadBytes(const abc::UiTextureRequest& request, std::uint64_t& upload_bytes) noexcept {
    constexpr std::uint64_t pitch_alignment = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    constexpr std::uint64_t placement_alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    const std::uint64_t row_bytes = static_cast<std::uint64_t>(request.width) * 4U;
    if (row_bytes == 0 || row_bytes > (std::numeric_limits<std::uint64_t>::max)() -
            (pitch_alignment - 1U)) {
        return false;
    }
    const std::uint64_t row_pitch =
        ((row_bytes + pitch_alignment - 1U) / pitch_alignment) * pitch_alignment;
    if (request.height > (std::numeric_limits<std::uint64_t>::max)() / row_pitch) return false;
    const std::uint64_t aligned_rows = row_pitch * request.height;
    if (aligned_rows > (std::numeric_limits<std::uint64_t>::max)() -
            (placement_alignment - 1U)) {
        return false;
    }
    upload_bytes = ((aligned_rows + placement_alignment - 1U) / placement_alignment) *
        placement_alignment;
    return upload_bytes != 0;
}

namespace {
bool AllocateUpload(ID3D12Device* device, Texture& entry, UINT width, UINT height,
    UINT strip_rows, std::uint64_t maximum_upload_bytes,
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint) noexcept {
    D3D12_HEAP_PROPERTIES default_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = width;
    texture.Height = height;
    texture.DepthOrArraySize = 1;
    texture.MipLevels = 1;
    texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture.SampleDesc.Count = 1;
    texture.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (FAILED(device->CreateCommittedResource(
            &default_heap, D3D12_HEAP_FLAG_NONE, &texture,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(entry.texture.ReleaseAndGetAddressOf())))) {
        return false;
    }

    texture.Height = strip_rows;
    UINT rows{};
    UINT64 row_bytes{};
    UINT64 upload_bytes{};
    device->GetCopyableFootprints(
        &texture, 0, 1, 0, &footprint, &rows, &row_bytes, &upload_bytes);
    const std::uint64_t source_row_bytes = static_cast<std::uint64_t>(width) * 4U;
    if (rows != strip_rows || row_bytes != source_row_bytes ||
        footprint.Footprint.RowPitch < source_row_bytes || upload_bytes == 0 ||
        upload_bytes > maximum_upload_bytes ||
        upload_bytes > static_cast<UINT64>((std::numeric_limits<SIZE_T>::max)())) {
        return false;
    }

    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC upload{};
    upload.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    upload.Width = upload_bytes;
    upload.Height = 1;
    upload.DepthOrArraySize = 1;
    upload.MipLevels = 1;
    upload.SampleDesc.Count = 1;
    upload.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(
            &upload_heap, D3D12_HEAP_FLAG_NONE, &upload,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(entry.upload.ReleaseAndGetAddressOf())))) {
        return false;
    }

    entry.upload_byte_size = upload_bytes;
    return true;
}

void RecordRows(ID3D12GraphicsCommandList* list, const Texture& entry,
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint, UINT y, bool last) noexcept {
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = entry.texture.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION source_location{};
    source_location.pResource = entry.upload.Get();
    source_location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source_location.PlacedFootprint = footprint;
    list->CopyTextureRegion(
        &destination, 0, y, 0, &source_location, nullptr);
    if (!last) return;

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = entry.texture.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    list->ResourceBarrier(1, &barrier);
}
}  // namespace

bool RecordRgbaUpload(ID3D12Device* device, ID3D12GraphicsCommandList* list,
    Texture& entry, const void* data, const UINT width, const UINT height,
    const std::uint64_t maximum_upload_bytes) noexcept {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    if (!AllocateUpload(device, entry, width, height, height, maximum_upload_bytes, footprint)) return false;
    const D3D12_RANGE read_range{};
    void* mapped{};
    if (FAILED(entry.upload->Map(0, &read_range, &mapped)) || mapped == nullptr) {
        entry.upload.Reset();
        return false;
    }
    const auto* source = static_cast<const std::uint8_t*>(data);
    auto* upload_destination = static_cast<std::uint8_t*>(mapped) + footprint.Offset;
    const auto source_row_bytes = static_cast<std::size_t>(width) * 4U;
    for (UINT row = 0; row < height; ++row) {
        std::memcpy(upload_destination + static_cast<std::size_t>(row) * footprint.Footprint.RowPitch,
            source + row * source_row_bytes, source_row_bytes);
    }
    const D3D12_RANGE written_range{0, static_cast<SIZE_T>(entry.upload_byte_size)};
    entry.upload->Unmap(0, &written_range);
    RecordRows(list, entry, footprint, 0, true);
    return true;
}

bool UploadFontTexture(ID3D12Device* device, Texture& entry,
    const unsigned char* alpha, UINT width, UINT height) noexcept {
    // The raster job owns this submission. A busy or replaced presentation
    // queue must not block the overlay or inherit an upload in progress.
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, desc.Type, allocator.Get(), nullptr,
            IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return false;
    }
    // Reuse a bounded upload heap only after the private queue has consumed
    // the previous strip. The GPU sees the same RGBA format and filter as ImGui.
    constexpr UINT kStripBytes = 8 * 1024 * 1024;
    const UINT rows = (std::min)(height, kStripBytes / (width * 4));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    if (!AllocateUpload(device, entry, width, height, rows, UINT64_MAX, footprint)) return false;
    const D3D12_RANGE no_read{};
    for (UINT y = 0; y < height; y += rows) {
        if (y && (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr)))) return false;
        const UINT count = (std::min)(rows, height - y);
        footprint.Footprint.Height = count;
        void* mapped{};
        if (FAILED(entry.upload->Map(0, &no_read, &mapped))) return false;
        auto* dst = static_cast<unsigned char*>(mapped) + footprint.Offset;
        for (UINT i = 0; i < count; ++i) {
            detail::ExpandFontPixels(reinterpret_cast<unsigned int*>(dst), alpha + (y + i) * width, width);
            dst += footprint.Footprint.RowPitch;
        }
        entry.upload->Unmap(0, nullptr);
        RecordRows(list.Get(), entry, footprint, y, y + count == height);
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* commands[]{list.Get()};
        queue->ExecuteCommandLists(1, commands);
        const UINT64 value = y + count;
        if (FAILED(queue->Signal(fence.Get(), value)) ||
            FAILED(fence->SetEventOnCompletion(value, nullptr)) ||
            fence->GetCompletedValue() != value) return false;
    }
    entry.upload.Reset();
    return true;
}

bool CreateTexture(RenderState& state, Texture& entry, const abc::UiTextureRequest& request,
    const std::uint64_t maximum_upload_bytes, std::size_t& pending_upload_count) noexcept {
    if (request.format == abc::UiTextureFormat::SharedD3D12) {
        if (state.device == nullptr || !request.shared_d3d12_handle) return false;
        DXGI_FORMAT view_format{};
        if (FAILED(OpenSharedTexture(state.device,request.shared_d3d12_handle.get(),
                request.width,request.height,entry.texture,view_format))) return false;
        if (!state.shader_descriptors.Allocate(&entry.cpu,&entry.gpu)) return false;
        if (request.flags & abi::kGPU_TEXTURE_V1_ALL_SHADER_STAGES)
            entry.read_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto view = SharedTextureView(view_format,
            (request.flags & abi::kGPU_TEXTURE_V1_FORCE_OPAQUE) != 0);
        state.device->CreateShaderResourceView(entry.texture.Get(),&view,entry.cpu);
        entry.release_fence = state.next_fence_value;
        entry.upload_byte_size = 0;
        entry.upload_fence = 0;
        return true;
    }
    if (state.device == nullptr || state.command_list == nullptr) return false;

    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    if (!state.shader_descriptors.Allocate(&cpu, &gpu)) return false;
    entry.cpu = cpu;
    entry.gpu = gpu;

    if (!RecordRgbaUpload(state.device, state.command_list, entry, request.encoded_bytes.data(),
            request.width, request.height, maximum_upload_bytes)) {
        return false;
    }
    ++pending_upload_count;
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipLevels = 1;
    state.device->CreateShaderResourceView(entry.texture.Get(), &view, entry.cpu);
    entry.release_fence = state.next_fence_value;
    entry.upload_fence = state.next_fence_value;
    return true;
}

bool CanReleaseFontAtlas(const RenderState& state, Texture& entry) noexcept {
    // A newly recorded UI frame has its own atlas and descriptor. Snapshot
    // the last frame that could have referenced this image exactly once.
    if (entry.release_fence == 0) {
        entry.release_fence = state.last_ui_replay_fence;
        for (const FrameContext& frame : state.frames) {
            entry.release_fence = (std::max)(entry.release_fence, frame.fence_value);
        }
    }
    return entry.release_fence == 0 ||
        (state.fence && state.fence->GetCompletedValue() >= entry.release_fence);
}

}  // namespace render::dx12
ABC_NAMESPACE_END
