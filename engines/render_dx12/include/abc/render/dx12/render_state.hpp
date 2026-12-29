#pragma once
#include <abc/brand_config.hpp>

#include <abc/render/dx12/interop.hpp>
#include <abc/render/dx12/frame_aux.hpp>
#include <abc/render/dx12/shader_resource_descriptor_allocator.hpp>
#include <abc/render/dx12/smoke_probe_policy.hpp>

#include <abc/render/embedded_host.hpp>
#include <atomic>
#include <mutex>
#include <optional>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace render::dx12 {

struct FrameContext {
    ID3D12CommandAllocator* allocator{};
    UINT64 fence_value{};
};

struct BackBufferTarget {
    D3D12_CPU_DESCRIPTOR_HANDLE render_target{};
    bool queue_confirmed{};
};

struct PixelProbeState {
    ID3D12Resource* before_overlay{};
    ID3D12Resource* after_overlay{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT row_count{};
    UINT64 row_size_bytes{};
    UINT64 total_bytes{};
    UINT64 fence_value{};
    SmokeProbePolicy policy;
    SmokeProbeTicket ticket;
    bool command_recorded{};
    bool pending{};
};

struct RenderState {
    IDXGISwapChain* source_swap_chain{};
    DXGI_FORMAT render_target_format{DXGI_FORMAT_UNKNOWN};
    RendererLifecycle renderer_before_resize{RendererLifecycle::Ready};
    void* execute_target{};
    std::shared_ptr<frame_aux::IChannel> frame_aux;
    std::mutex queue_mutex;
    EmbeddedQueueCapture queue_capture;
    ID3D12CommandQueue* render_queue{};
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> initial_render_queue;
    ID3D12CommandQueue* pending_resize_queue{};
    bool pending_resize_queue_valid{true};
    bool preserve_queue_on_plain_resize{true};
    IDXGISwapChain3* swap_chain{};
    ID3D12Device* device{};
    ID3D12DescriptorHeap* render_target_heap{};
    ID3D12DescriptorHeap* shader_heap{};
    ShaderResourceDescriptorAllocator shader_descriptors;
    ID3D12GraphicsCommandList* command_list{};
    ID3D12Fence* fence{};
    HANDLE fence_event{};
    std::vector<FrameContext> frames;
    std::vector<BackBufferTarget> targets;
    UINT64 back_buffer_epoch{};
    bool initial_swap_chain_attach{true};
    bool back_buffers_pending{};
    std::atomic<DWORD> present_thread{};
    std::atomic<ULONGLONG> next_buffer_probe_ms{};
    std::optional<UINT> last_present_count;
    std::optional<UINT> submitted_present_count;
    UINT64 next_fence_value{1};
    UINT64 last_ui_replay_fence{};
    bool submission_unfenced{};
    PixelProbeState pixel_probe;
    bool initialized{};
};

}  // namespace render::dx12
ABC_NAMESPACE_END
