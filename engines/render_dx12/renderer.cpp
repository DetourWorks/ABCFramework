#include <abc/render/dx12/renderer.hpp>
#include <abc/render/embedded_host.hpp>
#include <abc/render/embedded_ime.hpp>
#include <abc/liquid_glass.hpp>
#include <abc/render_glass_internal.hpp>

#include <backends/imgui_impl_dx12.h>
#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <sstream>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace render {
namespace dx12 {
namespace {

constexpr ULONGLONG kBufferProbeIntervalMs = 250;

void AllocateSrv(
    ImGui_ImplDX12_InitInfo* info,
    D3D12_CPU_DESCRIPTOR_HANDLE* cpu,
    D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
    if (cpu != nullptr) *cpu = {};
    if (gpu != nullptr) *gpu = {};
    if (info == nullptr || cpu == nullptr || gpu == nullptr) return;
    auto* state = static_cast<EmbeddedState*>(info->UserData);
    if (state == nullptr) return;
    static_cast<void>(GetState(*state).shader_descriptors.AllocateReserved(cpu, gpu));
}

void FreeSrv(
    ImGui_ImplDX12_InitInfo* info,
    D3D12_CPU_DESCRIPTOR_HANDLE cpu,
    D3D12_GPU_DESCRIPTOR_HANDLE gpu) {
    if (info == nullptr) return;
    auto* state = static_cast<EmbeddedState*>(info->UserData);
    if (state == nullptr) return;
    static_cast<void>(GetState(*state).shader_descriptors.Free(cpu, gpu));
}

bool WaitForFrame(
    EmbeddedState& state,
    FrameContext& frame,
    std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    if (frame.fence_value == 0 || GetState(state).fence == nullptr ||
        GetState(state).fence->GetCompletedValue() >= frame.fence_value) return true;
    if (GetState(state).fence_event == nullptr ||
        FAILED(GetState(state).fence->SetEventOnCompletion(frame.fence_value, GetState(state).fence_event))) {
        return false;
    }
    const auto bounded = (std::max)(timeout, std::chrono::milliseconds::zero());
    const auto maximum = static_cast<std::int64_t>(INFINITE - 1);
    const DWORD wait_milliseconds = static_cast<DWORD>(
        (std::min)(bounded.count(), maximum));
    if (WaitForSingleObject(GetState(state).fence_event, wait_milliseconds) != WAIT_OBJECT_0) {
        return false;
    }
    return GetState(state).fence->GetCompletedValue() >= frame.fence_value;
}

constexpr UINT kPixelProbeWidth = 32;
constexpr UINT kPixelProbeHeight = 32;
constexpr UINT64 kMaximumPixelProbeBytes = 1024ULL * 1024ULL;
constexpr std::uint32_t kPixelProbeRetryFrames = 30;

void NotifyPixelProbe(
    const EmbeddedState& state,
    std::uint64_t capture_generation,
    bool non_empty,
    bool success) noexcept {
    if (!state.diagnostics.pixel_probe) return;
    try {
        state.diagnostics.pixel_probe(capture_generation, non_empty, success);
    } catch (...) {
    }
}

void ReleasePixelProbeResources(PixelProbeState& probe) noexcept {
    Release(probe.before_overlay);
    Release(probe.after_overlay);
    probe.footprint = {};
    probe.row_count = 0;
    probe.row_size_bytes = 0;
    probe.total_bytes = 0;
    probe.fence_value = 0;
    probe.ticket = {};
    probe.command_recorded = false;
    probe.pending = false;
}

enum class PixelProbeReadback : std::uint8_t {
    Failed,
    Identical,
    Different,
};

PixelProbeReadback ReadbackResult(PixelProbeState& probe) noexcept {
    if (probe.before_overlay == nullptr || probe.after_overlay == nullptr ||
        !SmokeProbeFootprintValid(
            probe.row_count, probe.row_size_bytes,
            probe.footprint.Footprint.RowPitch, probe.total_bytes,
            kMaximumPixelProbeBytes)) {
        return PixelProbeReadback::Failed;
    }
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(probe.total_bytes)};
    void* before_mapping{};
    void* after_mapping{};
    if (FAILED(probe.before_overlay->Map(0, &read_range, &before_mapping)) ||
        before_mapping == nullptr) {
        return PixelProbeReadback::Failed;
    }
    if (FAILED(probe.after_overlay->Map(0, &read_range, &after_mapping)) ||
        after_mapping == nullptr) {
        const D3D12_RANGE written_range{};
        probe.before_overlay->Unmap(0, &written_range);
        return PixelProbeReadback::Failed;
    }

    const auto* before = static_cast<const std::uint8_t*>(before_mapping) +
        probe.footprint.Offset;
    const auto* after = static_cast<const std::uint8_t*>(after_mapping) +
        probe.footprint.Offset;
    bool differs{};
    for (UINT row = 0; row < probe.row_count && !differs; ++row) {
        const std::size_t offset =
            static_cast<std::size_t>(row) * probe.footprint.Footprint.RowPitch;
        differs = std::memcmp(
            before + offset, after + offset,
            static_cast<std::size_t>(probe.row_size_bytes)) != 0;
    }

    const D3D12_RANGE written_range{};
    probe.after_overlay->Unmap(0, &written_range);
    probe.before_overlay->Unmap(0, &written_range);
    return differs ? PixelProbeReadback::Different : PixelProbeReadback::Identical;
}

bool CompletePixelProbe(
    EmbeddedState& state, std::uint64_t observed_generation) noexcept {
    auto& probe = GetState(state).pixel_probe;
    if (!probe.pending || GetState(state).fence == nullptr || probe.fence_value == 0) {
        return false;
    }
    // Query the device before touching the fence or mapped readback memory.
    // A removed device may expose UINT64_MAX as its completed fence value;
    // both signals are terminal evidence failures rather than completed work.
    const bool device_ready = GetState(state).device != nullptr &&
        SUCCEEDED(GetState(state).device->GetDeviceRemovedReason());
    const UINT64 completed = device_ready
        ? GetState(state).fence->GetCompletedValue()
        : (std::numeric_limits<UINT64>::max)();
    const SmokeProbeFenceState fence_state = ClassifySmokeProbeFence(
        device_ready, completed, probe.fence_value);
    if (fence_state == SmokeProbeFenceState::Pending) {
        return false;
    }
    const SmokeProbeTicket ticket = probe.ticket;
    const PixelProbeReadback result = fence_state == SmokeProbeFenceState::Ready
        ? ReadbackResult(probe)
        : PixelProbeReadback::Failed;
    ReleasePixelProbeResources(probe);
    const bool readback_succeeded = result != PixelProbeReadback::Failed;
    const bool differs = result == PixelProbeReadback::Different;
    CompleteSmokeProbePolicy(
        probe.policy, ticket, observed_generation,
        readback_succeeded, differs, kPixelProbeRetryFrames);
    // Preserve the generation captured when the GPU commands were recorded.
    // The evidence session owns the final expected-generation check, so even
    // a late completion can be rejected atomically without being relabelled.
    if (ticket.capture_generation != 0) {
        NotifyPixelProbe(
            state, ticket.capture_generation, differs, readback_succeeded);
    }
    return true;
}

bool CreateReadbackBuffer(
    ID3D12Device* device, UINT64 size, ID3D12Resource** destination) noexcept {
    if (device == nullptr || destination == nullptr || size == 0 ||
        size > kMaximumPixelProbeBytes) {
        return false;
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = size;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(destination)));
}

bool PreparePixelProbe(
    EmbeddedState& state,
    ID3D12Resource* resource,
    std::uint64_t capture_generation) noexcept {
    auto& probe = GetState(state).pixel_probe;
    if (probe.pending || probe.command_recorded || GetState(state).device == nullptr) {
        return false;
    }
    if (!SmokeProbeReady(probe.policy)) return false;

    const D3D12_RESOURCE_DESC back_buffer = resource->GetDesc();
    if (capture_generation == 0 ||
        back_buffer.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        back_buffer.SampleDesc.Count != 1 ||
        back_buffer.Format == DXGI_FORMAT_UNKNOWN ||
        back_buffer.Width == 0 || back_buffer.Height == 0) {
        CompleteSmokeProbePolicy(
            probe.policy, CurrentSmokeProbeTicket(probe.policy),
            capture_generation, false, false, kPixelProbeRetryFrames);
        return false;
    }
    const SmokeProbeRegion region = ClampSmokeProbeRegion(
        back_buffer.Width, back_buffer.Height,
        kPixelProbeWidth, kPixelProbeHeight);
    if (!region) return false;
    D3D12_RESOURCE_DESC texture = back_buffer;
    texture.Width = region.width;
    texture.Height = region.height;
    texture.Flags = D3D12_RESOURCE_FLAG_NONE;
    GetState(state).device->GetCopyableFootprints(
        &texture, 0, 1, 0, &probe.footprint, &probe.row_count,
        &probe.row_size_bytes, &probe.total_bytes);
    if (!SmokeProbeFootprintValid(
            probe.row_count, probe.row_size_bytes,
            probe.footprint.Footprint.RowPitch, probe.total_bytes,
            kMaximumPixelProbeBytes) ||
        !CreateReadbackBuffer(
            GetState(state).device, probe.total_bytes, &probe.before_overlay) ||
        !CreateReadbackBuffer(
            GetState(state).device, probe.total_bytes, &probe.after_overlay)) {
        ReleasePixelProbeResources(probe);
        CompleteSmokeProbePolicy(
            probe.policy, CurrentSmokeProbeTicket(probe.policy),
            capture_generation, false, false, kPixelProbeRetryFrames);
        return false;
    }
    probe.ticket = CurrentSmokeProbeTicket(probe.policy);
    probe.command_recorded = true;
    return true;
}

D3D12_RESOURCE_BARRIER Transition(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

void CopyBackBuffer(
    ID3D12GraphicsCommandList* command_list,
    ID3D12Resource* back_buffer,
    ID3D12Resource* readback,
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint) noexcept {
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = readback;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = back_buffer;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const D3D12_BOX source_box{
        0, 0, 0,
        footprint.Footprint.Width,
        footprint.Footprint.Height,
        1};
    command_list->CopyTextureRegion(
        &destination, 0, 0, 0, &source, &source_box);
}

bool QueueUsesDevice(ID3D12CommandQueue* queue, ID3D12Device* device) noexcept {
    if (queue == nullptr || device == nullptr ||
        queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return false;
    }
    ID3D12Device* queue_device{};
    const bool queried = SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&queue_device)));
    auto* native_queue_device = AcquireNativeD3D12Interface<ID3D12Device>(queue_device);
    auto* native_device = AcquireNativeD3D12Interface<ID3D12Device>(device);
    const bool same = queried && native_queue_device != nullptr && native_device != nullptr &&
        SameComObject(native_queue_device, native_device);
    Release(native_queue_device);
    Release(native_device);
    Release(queue_device);
    return same;
}

}  // namespace

bool DrainFramesForResize(EmbeddedState& state) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (auto& frame : GetState(state).frames) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline || !WaitForFrame(
                state, frame,
                std::chrono::ceil<std::chrono::milliseconds>(deadline - now))) {
            const std::uint64_t capture_generation = CaptureGeneration(state);
            SynchronizeSmokeProbeCapture(
                GetState(state).pixel_probe.policy, capture_generation);
            static_cast<void>(CompletePixelProbe(state, capture_generation));
            return false;
        }
    }
    const std::uint64_t capture_generation = CaptureGeneration(state);
    SynchronizeSmokeProbeCapture(GetState(state).pixel_probe.policy, capture_generation);
    static_cast<void>(CompletePixelProbe(state, capture_generation));
    ReleasePixelProbeResources(GetState(state).pixel_probe);
    for (auto& frame : GetState(state).frames) frame.fence_value = 0;
    GetState(state).last_ui_replay_fence = 0;
    return true;
}

void ClearPendingResizeQueue(EmbeddedState& state) noexcept {
    Release(GetState(state).pending_resize_queue);
    GetState(state).pending_resize_queue_valid = true;
}

void SelectPendingResizeQueue(
    EmbeddedState& state,
    UINT present_queue_count,
    IUnknown* const* present_queues,
    bool validate_present_queues) noexcept {
    ClearPendingResizeQueue(state);
    if (state.render_api != EmbeddedRenderApi::D3D12) return;
    if (!validate_present_queues || present_queues == nullptr) {
        GetState(state).pending_resize_queue = AcquirePresentationQueue(
            GetState(state).source_swap_chain, kEmbeddedCreationQueue);
        // ResizeBuffers1 assigns queues only to its replacement buffers.
        // A later plain resize returns to the creation queue. Late attachment
        // can opt into preserving the initial queue when no factory binding exists.
        if (!GetState(state).pending_resize_queue && GetState(state).initial_render_queue) {
            GetState(state).pending_resize_queue = GetState(state).initial_render_queue.Get();
            GetState(state).pending_resize_queue->AddRef();
        }
        return;
    }
    // Zero preserves DXGI's current count. A previous resize may still be
    // waiting for its first Present, so the renderer's frame count can lag.
    UINT queue_count = present_queue_count;
    if (queue_count == 0) {
        DXGI_SWAP_CHAIN_DESC description{};
        if (SUCCEEDED(GetState(state).source_swap_chain->GetDesc(&description))) {
            queue_count = description.BufferCount;
        }
    }
    if (queue_count == 0 || present_queues == nullptr) {
        GetState(state).pending_resize_queue_valid = false;
        return;
    }

    ID3D12CommandQueue* selected{};
    for (UINT index = 0; index < queue_count; ++index) {
        ID3D12CommandQueue* candidate{};
        candidate = AcquireNativeD3D12Interface<ID3D12CommandQueue>(present_queues[index]);
        if (candidate == nullptr ||
            !QueueUsesDevice(candidate, GetState(state).device) ||
            (selected != nullptr && !SameComObject(selected, candidate))) {
            Release(candidate);
            Release(selected);
            GetState(state).pending_resize_queue_valid = false;
            return;
        }
        if (selected == nullptr) {
            selected = candidate;
        } else {
            Release(candidate);
        }
    }
    GetState(state).pending_resize_queue = selected;
}

namespace {

// The DXGI creation binding is valid after a known plain ResizeBuffers only.
// An unseen resize may be ResizeBuffers1 with a different queue per buffer.
Microsoft::WRL::ComPtr<ID3D12CommandQueue> BufferQueue(
    EmbeddedState& state, ID3D12Resource* buffer) noexcept {
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    queue.Attach(AcquirePresentationQueue(buffer));
    if (!queue) {
        queue = (GetState(state).frame_aux ? GetState(state).frame_aux->BufferWriter(buffer) : Microsoft::WRL::ComPtr<ID3D12CommandQueue>{});
        if (queue) BindBufferQueue(buffer, queue.Get());
    }
    return queue;
}

void InitializeD3D12Glass(const EmbeddedState& state, UINT descriptor_increment) {
    // The glass pipelines bake in the RTV format. Keep their descriptors in
    // the reserved slots of the host heap across format changes.
    auto cpu = GetState(state).shader_heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = GetState(state).shader_heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(kEmbeddedShaderResourceDescriptorCapacity) * descriptor_increment;
    gpu.ptr += static_cast<UINT64>(kEmbeddedShaderResourceDescriptorCapacity) * descriptor_increment;
    static_cast<void>(abc::glass::InitializeRendererD3D12(
        GetState(state).device, GetState(state).render_target_format, true, cpu.ptr, gpu.ptr, descriptor_increment));
}

bool ReconfigureFramesAfterResize(
    EmbeddedState& state,
    const DXGI_SWAP_CHAIN_DESC& description,
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue) {
    const bool format_changed = description.BufferDesc.Format != GetState(state).render_target_format;
    const bool frame_layout_changed = description.BufferCount != GetState(state).targets.size() || format_changed;
    const bool queue_changed = !SameComObject(queue.Get(), GetState(state).render_queue);
    if (!frame_layout_changed && !queue_changed) return true;
    // The caller holds the plugin lock for this entire device handoff.
    if (GetState(state).initialized) {
        if (state.plugin_ui_device_active) {
            state.plugins->OnUiDeviceLost();
            state.plugin_ui_device_active = false;
        }
        GetState(state).shader_descriptors.ReleaseReserved();
        ImGui_ImplDX12_Shutdown();
        GetState(state).initialized = false;
    }
    if (queue_changed) {
        Release(GetState(state).render_queue);
        GetState(state).render_queue = queue.Detach();
    }
    if (frame_layout_changed) {
        for (auto& frame : GetState(state).frames) Release(frame.allocator);
        GetState(state).frames.clear();
        Release(GetState(state).render_target_heap);

        D3D12_DESCRIPTOR_HEAP_DESC heap_description{};
        heap_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap_description.NumDescriptors = description.BufferCount;
        if (description.BufferCount == 0 || FAILED(GetState(state).device->CreateDescriptorHeap(
                &heap_description, IID_PPV_ARGS(&GetState(state).render_target_heap)))) return false;

        GetState(state).targets.resize(description.BufferCount);
        GetState(state).frames.resize(description.BufferCount + 1);
        for (auto& frame : GetState(state).frames) {
            if (FAILED(GetState(state).device->CreateCommandAllocator(
                    D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator)))) return false;
        }
    }

    ImGui_ImplDX12_InitInfo init_info{};
    init_info.Device = GetState(state).device;
    init_info.CommandQueue = GetState(state).render_queue;
    init_info.NumFramesInFlight = static_cast<int>(GetState(state).frames.size());
    init_info.RTVFormat = description.BufferDesc.Format;
    init_info.DSVFormat = DXGI_FORMAT_UNKNOWN;
    init_info.SrvDescriptorHeap = GetState(state).shader_heap;
    init_info.UserData = &state;
    init_info.SrvDescriptorAllocFn = AllocateSrv;
    init_info.SrvDescriptorFreeFn = FreeSrv;
    if (!ImGui_ImplDX12_Init(&init_info)) return false;
    GetState(state).initialized = true;
    GetState(state).render_target_format = description.BufferDesc.Format;
    if (format_changed) {
        InitializeD3D12Glass(state, GetState(state).device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV));
    }
    state.plugin_ui_device_active = true;
    return state.plugins->OnUiDeviceRebuilt();
}

bool BindD3D12BackBuffers(EmbeddedState& state) {
    // D3D12 descriptors do not own resources. Only the local GetBuffer
    // references must be released before another overlay can resize.
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, DXGI_MAX_SWAP_CHAIN_BUFFERS> buffers;
    if (GetState(state).targets.size() > buffers.size()) return false;
    const UINT64 epoch = ++GetState(state).back_buffer_epoch;
    auto render_target = GetState(state).render_target_heap->GetCPUDescriptorHandleForHeapStart();
    const UINT increment = GetState(state).device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT index = 0; index < GetState(state).targets.size(); ++index) {
        auto& buffer = buffers[index];
        if (FAILED(GetState(state).source_swap_chain->GetBuffer(index, IID_PPV_ARGS(&buffer))) ||
            FAILED(buffer->SetPrivateData(kBackBufferEpoch, sizeof(epoch), &epoch))) return false;
        const auto bound = BufferQueue(state, buffer.Get());
        GetState(state).targets[index].queue_confirmed = SameComObject(bound.Get(), GetState(state).render_queue);
        GetState(state).targets[index].render_target = render_target;
        GetState(state).device->CreateRenderTargetView(buffer.Get(), nullptr, render_target);
        render_target.ptr += increment;
    }
    if (GetState(state).frame_aux) static_cast<void>(GetState(state).frame_aux->Initialize(GetState(state).device, GetState(state).render_queue,
        GetState(state).source_swap_chain, std::span(buffers).first(GetState(state).targets.size()),
        GetState(state).render_target_format, epoch));
    GetState(state).back_buffers_pending = false;
    GetState(state).initial_swap_chain_attach = false;
    return true;
}

bool RebuildBackBuffersAfterResize(
    EmbeddedState& state, Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue) {
    if (!GetState(state).back_buffers_pending && ((GetState(state).frame_aux && !GetState(state).frame_aux->Release()) || !DrainFramesForResize(state))) {
        return false;
    }

    // Defer the handoff while Game or Lifecycle owns the UI.
    // No device objects have been invalidated, so the next Present can retry.
    std::unique_lock plugin_lock(*state.plugin_mutex, std::try_to_lock);
    if (!plugin_lock.owns_lock()) return false;
    DXGI_SWAP_CHAIN_DESC description{};
    const bool configured = SUCCEEDED(GetState(state).source_swap_chain->GetDesc(&description)) &&
        ReconfigureFramesAfterResize(state, description, std::move(queue));
    plugin_lock.unlock();
    if (!configured || !BindD3D12BackBuffers(state)) {
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::Cold));
        return false;
    }
    static_cast<void>(GetState(state).source_swap_chain->SetPrivateDataInterface(
        kEmbeddedPresentationQueue, GetState(state).render_queue));
    return true;
}

void SuspendForMissingQueue(EmbeddedState& state, const char* reason) {
    if (state.renderer.load() == RendererLifecycle::WaitingForQueue) return;
    state.renderer = RendererLifecycle::WaitingForQueue;
    UpdateMenuCursor(state, false);
    SuspendEmbeddedInput(state);
    ReportRenderEvent(state, "render.queue_wait", reason);
}

// Only the Present owner may query DXGI. If both Present and Resize are
// forwarded elsewhere, ordinary proxy textures have no display flag and
// cannot identify themselves to the barrier observer until we see GetBuffer.
void ObserveReplacementBuffers(EmbeddedState& state) {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(GetState(state).source_swap_chain->GetDesc(&desc))) return;
    for (UINT i = 0; i < desc.BufferCount; ++i) {
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        if (FAILED(GetState(state).source_swap_chain->GetBuffer(i, IID_PPV_ARGS(&buffer)))) continue;
        if (!BackBufferEpoch(buffer.Get())) {
            static_cast<void>((GetState(state).frame_aux ? GetState(state).frame_aux->BufferWriter(buffer.Get()) : Microsoft::WRL::ComPtr<ID3D12CommandQueue>{}));
        }
    }
}

}  // namespace

bool Initialize(EmbeddedState& state, IDXGISwapChain* swap_chain) {
    IDXGISwapChain3* swap_chain3{};
    Microsoft::WRL::ComPtr<ID3D12Resource> current;
    if (FAILED(swap_chain->QueryInterface(IID_PPV_ARGS(&swap_chain3))) ||
        FAILED(swap_chain->GetBuffer(swap_chain3->GetCurrentBackBufferIndex(),
            IID_PPV_ARGS(&current))) || BackBufferEpoch(current.Get()) == kUnsupportedQueueEpoch) {
        Release(swap_chain3);
        state.renderer = RendererLifecycle::Cold;
        return false;
    }
    ID3D12Device* device{};
    ID3D12Device* source_device{};
    if (SUCCEEDED(swap_chain->GetDevice(IID_PPV_ARGS(&source_device)))) {
        device = AcquireNativeD3D12Interface<ID3D12Device>(source_device);
    }
    Release(source_device);
    ID3D12CommandQueue* queue = BufferQueue(state, current.Get()).Detach();
    if (!QueueUsesDevice(queue, device)) Release(queue);
    bool bind_initial_queue{};
    if (queue == nullptr && GetState(state).initial_swap_chain_attach) {
        // Creation evidence does not depend on the optional buffer-writer
        // observer. Late attachment may instead use a captured queue. Neither
        // is evidence for replacement buffers after an unseen resize.
        queue = AcquirePresentationQueue(swap_chain, kEmbeddedCreationQueue);
        if (!QueueUsesDevice(queue, device)) Release(queue);
        if (queue == nullptr) {
            std::scoped_lock lock(GetState(state).queue_mutex);
            queue = GetState(state).queue_capture.Acquire(GetCurrentThreadId());
            if (!QueueUsesDevice(queue, device)) {
                Release(queue);
                queue = GetState(state).queue_capture.AcquireLatest();
                if (!QueueUsesDevice(queue, device)) Release(queue);
            }
        }
        bind_initial_queue = queue != nullptr;
    }
    if (queue == nullptr) {
        Release(device);
        Release(swap_chain3);
        // Normal for the first frames, permanent if the submission hook never
        // delivers. Repeat with the live evidence so the two cases can be told
        // apart: the counters say whether the hook ran at all, the target
        // description says whether the detour is still the one installed here,
        // and the swap chain description says which API it belongs to.
        static std::atomic<long long> next_report{};
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        long long expected = next_report.load(std::memory_order_relaxed);
        if (now >= expected &&
            next_report.compare_exchange_strong(
                expected, now + std::chrono::steady_clock::duration(
                    std::chrono::seconds(5)).count())) {
            std::ostringstream detail;
            detail << "submissionHookCalls="
                   << state.execute_hook_calls.load(std::memory_order_relaxed)
                   << " directQueues="
                   << state.execute_direct_queues.load(std::memory_order_relaxed)
                   << " queueTypeMask=0x" << std::hex
                   << state.observed_queue_types.load(std::memory_order_relaxed) << std::dec
                   << ' ' << DescribeEmbeddedSubmissionTarget()
                   << ' ' << DescribeSwapChainApi(swap_chain);
            ReportEmbeddedGate(state, "no direct command queue captured yet", detail.str());
        }
        state.renderer = RendererLifecycle::Cold;
        return false;
    }

    DXGI_SWAP_CHAIN_DESC description{};
    if (FAILED(swap_chain->GetDesc(&description)) || description.BufferCount == 0 ||
        description.OutputWindow == nullptr) {
        ReportEmbeddedGate(
            state, "swap chain is not a usable D3D12 target "
            "(no IDXGISwapChain3, matching native device/queue, or output window)");
        Release(queue);
        Release(device);
        Release(swap_chain3);
        state.renderer = RendererLifecycle::Cold;
        return false;
    }
    const auto output_area = ValidateOutputWindow(state, description.OutputWindow);
    if (output_area == 0) {
        Release(queue);
        Release(device);
        Release(swap_chain3);
        state.renderer = RendererLifecycle::Cold;
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC render_target_heap_description{};
    render_target_heap_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    render_target_heap_description.NumDescriptors = description.BufferCount;
    D3D12_DESCRIPTOR_HEAP_DESC shader_heap_description{};
    shader_heap_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    shader_heap_description.NumDescriptors =
        kEmbeddedShaderResourceDescriptorCapacity +
        static_cast<UINT>(abc::glass::kD3D12DescriptorCount);
    shader_heap_description.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(
            &render_target_heap_description, IID_PPV_ARGS(&GetState(state).render_target_heap))) ||
        FAILED(device->CreateDescriptorHeap(
            &shader_heap_description, IID_PPV_ARGS(&GetState(state).shader_heap))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&GetState(state).fence)))) {
        Release(queue);
        Release(device);
        Release(swap_chain3);
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    const UINT shader_descriptor_increment = device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!GetState(state).shader_descriptors.Configure(
            GetState(state).shader_heap->GetCPUDescriptorHandleForHeapStart(),
            GetState(state).shader_heap->GetGPUDescriptorHandleForHeapStart(),
            shader_descriptor_increment,
            kEmbeddedShaderResourceDescriptorCapacity)) {
        Release(queue);
        Release(device);
        Release(swap_chain3);
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    GetState(state).fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (GetState(state).fence_event == nullptr) {
        Release(queue);
        Release(device);
        Release(swap_chain3);
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }

    // After the host signals its own frame fence, our overlay for that buffer
    // can still be in flight. Give command recording and ImGui one spare slot.
    GetState(state).targets.resize(description.BufferCount);
    GetState(state).frames.resize(description.BufferCount + 1);
    for (auto& frame : GetState(state).frames) {
        if (FAILED(device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator)))) {
            Release(queue);
            Release(device);
            Release(swap_chain3);
            static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
            return false;
        }
    }
    if (FAILED(device->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, GetState(state).frames[0].allocator, nullptr,
            IID_PPV_ARGS(&GetState(state).command_list)))) {
        Release(queue);
        Release(device);
        Release(swap_chain3);
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    GetState(state).command_list->Close();

    GetState(state).swap_chain = swap_chain3;
    swap_chain->AddRef();
    GetState(state).source_swap_chain = swap_chain;
    GetState(state).device = device;
    state.window = description.OutputWindow;
    state.selected_area = output_area;
    if (!InitializeHostImGui(state)) {
        Release(queue);
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    ImGui_ImplDX12_InitInfo init_info{};
    init_info.Device = GetState(state).device;
    init_info.CommandQueue = queue;
    init_info.NumFramesInFlight = static_cast<int>(GetState(state).frames.size());
    init_info.RTVFormat = description.BufferDesc.Format;
    init_info.DSVFormat = DXGI_FORMAT_UNKNOWN;
    init_info.SrvDescriptorHeap = GetState(state).shader_heap;
    init_info.UserData = &state;
    init_info.SrvDescriptorAllocFn = AllocateSrv;
    init_info.SrvDescriptorFreeFn = FreeSrv;
    const bool renderer_initialized = ImGui_ImplDX12_Init(&init_info);
    if (!renderer_initialized) {
        Release(queue);
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    GetState(state).render_queue = queue;
    if (GetState(state).preserve_queue_on_plain_resize) {
        GetState(state).initial_render_queue = queue;
    }
    GetState(state).render_target_format = description.BufferDesc.Format;
    GetState(state).initialized = true;
    state.render_api = EmbeddedRenderApi::D3D12;
    if (bind_initial_queue) BindBufferQueues(swap_chain, queue);
    if (!BindD3D12BackBuffers(state)) {
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    InitializeD3D12Glass(state, shader_descriptor_increment);
    return true;
}

std::optional<UINT> TryLockSubmission(EmbeddedState& state, std::unique_lock<std::mutex>& render_lock,
    std::uintptr_t presented_buffer) {
    // Normally the count has advanced by exactly one since entry to
    // the last Present. Only fill in when DXGI advanced again without
    // us. Stay on the render owner, never wait on an unrelated submit.
    if (presented_buffer) state.display_submissions.fetch_add(1, std::memory_order_relaxed);
    if (!render_lock.try_lock() || !HasRenderer(state.renderer.load()) ||
        GetState(state).present_thread != GetCurrentThreadId()) return std::nullopt;
    if (!presented_buffer) {
        GetState(state).next_buffer_probe_ms = GetTickCount64() + kBufferProbeIntervalMs;
    } else {
        state.render_thread_submissions.fetch_add(1, std::memory_order_relaxed);
    }
    UINT present_count{};
    if (!GetState(state).last_present_count || FAILED(GetState(state).source_swap_chain->GetLastPresentCount(&present_count)) ||
        present_count - *GetState(state).last_present_count < 2 ||
        GetState(state).submitted_present_count == present_count) return std::nullopt;
    if (!presented_buffer) {
        ObserveReplacementBuffers(state);
        return std::nullopt; // Registration never authorizes a draw.
    }
    return present_count;
}

bool BeginFrame(EmbeddedState& state, IDXGISwapChain* swap_chain, ID3D12CommandQueue* submission,
    std::uintptr_t presented_buffer, Frame& frame, PerformanceTimer& setup_timer, bool sampled) {
    if (!submission) {
        GetState(state).next_buffer_probe_ms = GetTickCount64() + kBufferProbeIntervalMs;
        GetState(state).present_thread = GetCurrentThreadId();
        GetState(state).last_present_count.reset();
        UINT present_count{};
        if (SUCCEEDED(swap_chain->GetLastPresentCount(&present_count))) {
            GetState(state).last_present_count = present_count;
        }
        // A forwarding overlay can return to the ordinary Present path
        // in the very frame we just drew on the direct queue.
        const auto submitted = std::exchange(GetState(state).submitted_present_count, std::nullopt);
        if (submitted && submitted == GetState(state).last_present_count) return false;
    }
    const UINT index = GetState(state).swap_chain->GetCurrentBackBufferIndex();
    if (FAILED(swap_chain->GetBuffer(index, IID_PPV_ARGS(&frame.back_buffer)))) return false;
    if (submission && reinterpret_cast<std::uintptr_t>(frame.back_buffer.Get()) != presented_buffer) return false;
    const auto epoch = BackBufferEpoch(frame.back_buffer.Get());
    if (epoch == kUnsupportedQueueEpoch) {
        SuspendForMissingQueue(state, "Waiting for a supported ResizeBuffers queue set");
        return false;
    }
    const bool missed_resize = !GetState(state).back_buffers_pending && epoch != GetState(state).back_buffer_epoch;
    if (GetState(state).back_buffers_pending || missed_resize) {
        auto queue = BufferQueue(state, frame.back_buffer.Get());
        if (!QueueUsesDevice(queue.Get(), GetState(state).device)) {
            SuspendForMissingQueue(state, missed_resize
                ? "Waiting for a writer after an external buffer replacement"
                : "Waiting for a writer after ResizeBuffers");
            return false;
        }
        if (submission && !SameComObject(queue.Get(), submission)) return false;
        if (!RebuildBackBuffersAfterResize(state, std::move(queue))) return false;
        ReportRenderEvent(state, "render.buffers_rebound", missed_resize
            ? "Rebound externally replaced buffers" : "Rebound buffers after ResizeBuffers");
        if (missed_resize) {
            UpdateOutputArea(state);
            RearmSmokeProbeAfterResize(GetState(state).pixel_probe.policy);
        }
    }
    auto& device = GetState(state);
    if (index >= device.targets.size()) return false;
    auto& target = device.targets[index];
    frame.render_target = target.render_target;
    // Flip order is independent of submission order. A cancelled draw uses
    // no slot, while every submitted frame keeps its allocator until fenced.
    frame.context = &device.frames[(device.next_fence_value - 1) % device.frames.size()];
    if (!target.queue_confirmed) {
        // A missed ResizeBuffers1 may supply a different queue per index.
        auto writer = BufferQueue(state, frame.back_buffer.Get());
        if (!writer) {
            SuspendForMissingQueue(state, "Waiting for the current buffer's presentation queue");
            return false;
        }
        if (!SameComObject(writer.Get(), GetState(state).render_queue)) {
            // Retire the entire set, exactly as for an observed mixed
            // ResizeBuffers1. The next replacement has fresh resources.
            BindBufferQueues(swap_chain, nullptr, false);
            if (GetState(state).frame_aux) static_cast<void>(GetState(state).frame_aux->Release());
            SuspendForMissingQueue(state, "Mixed presentation queues on replacement buffers");
            return false;
        }
        target.queue_confirmed = true;
    }
    if (submission && !SameComObject(submission, GetState(state).render_queue)) return false;
    if (state.renderer.load() == RendererLifecycle::WaitingForQueue) {
        state.renderer = RendererLifecycle::Ready;
        if (state.input_installed) if (state.ime) state.ime->RequestApply();
        ReportRenderEvent(state, "render.queue_resumed", "Back buffer queue confirmed");
    }
    frame.capture_generation = CaptureGeneration(state);
    SynchronizeSmokeProbeCapture(GetState(state).pixel_probe.policy, frame.capture_generation);
    static_cast<void>(CompletePixelProbe(state, frame.capture_generation));
    setup_timer.Stop();
    PerformanceTimer fence_timer(
        state.performance, EmbeddedPerformanceStage::RenderFenceWait, sampled);
    const bool frame_ready = WaitForFrame(state, *frame.context);
    fence_timer.Stop();
    if (!frame_ready) return false;
    PerformanceTimer reset_timer(
        state.performance, EmbeddedPerformanceStage::RenderFrameReset, sampled);
    if (FAILED(frame.context->allocator->Reset()) ||
        FAILED(GetState(state).command_list->Reset(frame.context->allocator, nullptr))) {
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    frame.probing = frame.capture_generation != 0 &&
        PreparePixelProbe(state, frame.back_buffer.Get(), frame.capture_generation);
    reset_timer.Stop();
    return true;
}

bool Submit(EmbeddedState& state, const Frame& current,
    std::optional<UINT> submission_present, bool sampled, bool replay) {
    auto& frame = *current.context;
    PerformanceTimer command_timer(
        state.performance, EmbeddedPerformanceStage::RenderCommands, sampled);
    if (current.probing) {
        auto to_copy = Transition(
            current.back_buffer.Get(), D3D12_RESOURCE_STATE_PRESENT,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        GetState(state).command_list->ResourceBarrier(1, &to_copy);
        CopyBackBuffer(
            GetState(state).command_list, current.back_buffer.Get(),
            GetState(state).pixel_probe.before_overlay, GetState(state).pixel_probe.footprint);
        auto to_render_target = Transition(
            current.back_buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        GetState(state).command_list->ResourceBarrier(1, &to_render_target);
    } else {
        auto to_render_target = Transition(
            current.back_buffer.Get(), D3D12_RESOURCE_STATE_PRESENT,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        GetState(state).command_list->ResourceBarrier(1, &to_render_target);
    }
    GetState(state).command_list->OMSetRenderTargets(1, &current.render_target, FALSE, nullptr);
    ID3D12DescriptorHeap* heaps[]{GetState(state).shader_heap};
    GetState(state).command_list->SetDescriptorHeaps(1, heaps);
    abc::glass::BeginD3D12Frame(GetState(state).command_list, current.back_buffer.Get(),
        current.render_target, GetState(state).shader_heap);
    {
        abc::glass::detail::DrawCallbackScope callbacks;
        if (auto* data = ImGui::GetDrawData(); data && callbacks.Prepare(*data, replay)) {
            ImGui_ImplDX12_RenderDrawData(data, GetState(state).command_list);
        }
    }
    if (current.probing) {
        auto to_copy = Transition(
            current.back_buffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        GetState(state).command_list->ResourceBarrier(1, &to_copy);
        CopyBackBuffer(
            GetState(state).command_list, current.back_buffer.Get(),
            GetState(state).pixel_probe.after_overlay, GetState(state).pixel_probe.footprint);
        auto to_present = Transition(
            current.back_buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_PRESENT);
        GetState(state).command_list->ResourceBarrier(1, &to_present);
    } else {
        auto to_present = Transition(
            current.back_buffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PRESENT);
        GetState(state).command_list->ResourceBarrier(1, &to_present);
    }
    if (FAILED(GetState(state).command_list->Close())) {
        if (current.probing) ReleasePixelProbeResources(GetState(state).pixel_probe);
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    command_timer.Stop();
    PerformanceTimer submit_timer(
        state.performance, EmbeddedPerformanceStage::RenderSubmit, sampled);
    ID3D12CommandList* command_lists[]{GetState(state).command_list};
    ID3D12CommandQueue* queue = GetState(state).render_queue;
    if (queue == nullptr) {
        if (current.probing) ReleasePixelProbeResources(GetState(state).pixel_probe);
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    queue->ExecuteCommandLists(1, command_lists);
    const UINT64 signal_value = GetState(state).next_fence_value++;
    frame.fence_value = signal_value;
    if (current.probing) {
        GetState(state).pixel_probe.command_recorded = false;
        GetState(state).pixel_probe.pending = true;
        GetState(state).pixel_probe.fence_value = signal_value;
    }
    if (FAILED(queue->Signal(GetState(state).fence, signal_value))) {
        GetState(state).submission_unfenced = true;
        state.renderer = RendererLifecycle::DeviceLost;
        return false;
    }
    submit_timer.Stop();
    if (submission_present) {
        GetState(state).submitted_present_count = submission_present;
        GetState(state).next_buffer_probe_ms = GetTickCount64() + kBufferProbeIntervalMs;
    }
    return true;
}

void CancelFrame(EmbeddedState& state, const Frame& frame) noexcept {
    static_cast<void>(GetState(state).command_list->Close());
    if (frame.probing) ReleasePixelProbeResources(GetState(state).pixel_probe);
}

bool ResolvePendingSubmission(EmbeddedState& state) {
    std::uint64_t capture_generation = CaptureGeneration(state);
    SynchronizeSmokeProbeCapture(GetState(state).pixel_probe.policy, capture_generation);
    static_cast<void>(CompletePixelProbe(state, capture_generation));
    if (GetState(state).submission_unfenced) {
        const HRESULT removed_reason = GetState(state).device != nullptr
            ? GetState(state).device->GetDeviceRemovedReason()
            : DXGI_ERROR_DEVICE_REMOVED;
        if (SUCCEEDED(removed_reason)) {
            UINT64 submitted_value{};
            for (const auto& frame : GetState(state).frames) {
                submitted_value = (std::max)(submitted_value, frame.fence_value);
            }
            if (submitted_value == 0 || GetState(state).render_queue == nullptr ||
                GetState(state).fence == nullptr ||
                FAILED(GetState(state).render_queue->Signal(GetState(state).fence, submitted_value))) {
                return false;
            }
        } else {
            capture_generation = CaptureGeneration(state);
            SynchronizeSmokeProbeCapture(
                GetState(state).pixel_probe.policy, capture_generation);
            static_cast<void>(CompletePixelProbe(state, capture_generation));
            for (auto& frame : GetState(state).frames) frame.fence_value = 0;
            ReleasePixelProbeResources(GetState(state).pixel_probe);
        }
        GetState(state).submission_unfenced = false;
    }
    return true;
}

bool DrainForShutdown(EmbeddedState& state) {
    if (GetState(state).fence != nullptr) {
        for (auto& frame : GetState(state).frames) {
            if (!WaitForFrame(state, frame, std::chrono::milliseconds(100))) return false;
        }
    }
    const auto capture_generation = CaptureGeneration(state);
    SynchronizeSmokeProbeCapture(GetState(state).pixel_probe.policy, capture_generation);
    static_cast<void>(CompletePixelProbe(state, capture_generation));
    ReleasePixelProbeResources(GetState(state).pixel_probe);
    return true;
}

void ReleaseDevice(RenderState& device) {
    device.last_ui_replay_fence = 0;
    if (device.fence_event != nullptr) {
        CloseHandle(device.fence_event);
        device.fence_event = nullptr;
    }
    for (auto& frame : device.frames) Release(frame.allocator);
    device.frames.clear();
    device.targets.clear();
    Release(device.fence);
    Release(device.command_list);
    Release(device.shader_heap);
    Release(device.render_target_heap);
    Release(device.device);
}

void ReleaseSwapChain(EmbeddedState& state) {
    {
        std::scoped_lock lock(GetState(state).queue_mutex);
        GetState(state).queue_capture.Clear();
    }
    GetState(state).initial_swap_chain_attach = true;
    GetState(state).back_buffers_pending = false;
    GetState(state).present_thread = 0;
    GetState(state).last_present_count.reset();
    GetState(state).submitted_present_count.reset();
    ClearPendingResizeQueue(state);
    GetState(state).initial_render_queue.Reset();
    Release(GetState(state).render_queue);
    Release(GetState(state).swap_chain);
}

void CompleteResize(EmbeddedState& state, HRESULT result) {
    state.completed_ui_frame = false;
    // DXGI leaves the old buffers and queues intact on failure, even
    // when an overlay supplied an unusable ResizeBuffers1 queue array.
    // A successful mixed-queue resize can be followed by a normal one.
    if (SUCCEEDED(result)) {
        GetState(state).submitted_present_count.reset();
        BindBufferQueues(GetState(state).source_swap_chain, GetState(state).pending_resize_queue,
            GetState(state).pending_resize_queue_valid);
    } else {
        ReportRenderEvent(state, "render.resize_failed", "Keeping the previous back buffers", result);
    }
    // Resume on the render owner, including after a failed resize that
    // kept the old buffers but retired the auxiliary channel.
    GetState(state).back_buffers_pending = true;
}

}  // namespace dx12

namespace dx12 {
void CaptureCommandQueue(EmbeddedState& owner, ID3D12CommandQueue* queue) {
    auto* state = &owner;
    state->execute_hook_calls.fetch_add(1, std::memory_order_relaxed);
    if (queue == nullptr || HasRenderer(state->renderer.load(std::memory_order_acquire))) {
        return;
    }
    const D3D12_COMMAND_LIST_TYPE type = queue->GetDesc().Type;
    if (type >= 0 && type < 31) {
        state->observed_queue_types.fetch_or(
            1u << static_cast<unsigned>(type), std::memory_order_relaxed);
    }
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    state->execute_direct_queues.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock(GetState(*state).queue_mutex);
    GetState(*state).queue_capture.Observe(GetCurrentThreadId(), queue);
}

}  // namespace dx12
}  // namespace render
ABC_NAMESPACE_END
