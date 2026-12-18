#include "backend_internal.hpp"
#include <abc/render/dx11/ui_resource_backend.hpp>
#include <abc/liquid_glass.hpp>
#include <imgui.h>
#include <backends/imgui_impl_dx11.h>
#include <wrl/client.h>
#include <sstream>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace render::dx11 {
namespace {

bool PreferSwapChain(
    const EmbeddedState& state, const DXGI_SWAP_CHAIN_DESC& description,
    const std::uint64_t candidate_area) {
    if (state.window == nullptr || !IsWindow(state.window) || !IsWindowVisible(state.window)) return true;
    if (candidate_area > state.selected_area + state.selected_area / 4) return true;
    // A replacement chain for the same HWND need not be larger. Keeping the
    // retired chain leaves the startup modal invisible while input stays gated.
    // Wait for the selected chain to stop presenting so concurrent proxy chains
    // do not repeatedly replace a live renderer.
    constexpr auto kSourceIdleTimeout = std::chrono::milliseconds(250);
    return std::chrono::steady_clock::now() - Native(state).last_source_present >= kSourceIdleTimeout &&
        description.OutputWindow == state.window;
}

bool CreateD3D11RenderTarget(EmbeddedState& state) {
    if (Native(state).device == nullptr || Native(state).source_swap_chain == nullptr) return false;
    return Native(state).render_target.Update(Native(state).device, Native(state).source_swap_chain);
}

bool HasOverlayDrawCommands(const ImDrawData* data) noexcept {
    return data != nullptr && data->CmdListsCount > 0 &&
        data->DisplaySize.x > 0.0f && data->DisplaySize.y > 0.0f;
}

void ReleaseD3D11RenderTarget(EmbeddedState& state) noexcept {
    Native(state).render_target.Reset();
}

void SelectSwapChain(EmbeddedState& state, IDXGISwapChain* const swap_chain) noexcept {
    void* const* const bridge = Native(state).bridge_vtable.load(std::memory_order_acquire);
    Native(state).source_swap_chain_owned = bridge == nullptr ||
        *reinterpret_cast<void* const* const*>(swap_chain) != bridge;
    if (Native(state).source_swap_chain_owned) swap_chain->AddRef();
    Native(state).source_swap_chain = swap_chain;
}

// Takes the state's reference, if it holds one.
Microsoft::WRL::ComPtr<IDXGISwapChain> RetireSwapChain(EmbeddedState& state) noexcept {
    Microsoft::WRL::ComPtr<IDXGISwapChain> retired;
    auto* const swap_chain = std::exchange(Native(state).source_swap_chain, nullptr);
    if (std::exchange(Native(state).source_swap_chain_owned, false)) retired.Attach(swap_chain);
    return retired;
}

// A chain that replaced a borrowed one can be allocated at the same address.
// `device` is the one the chain belongs to now.
bool BorrowedSourceChanged(const EmbeddedState& state, ID3D11Device* const device) {
    if (Native(state).source_swap_chain_owned || Native(state).source_swap_chain == nullptr) return false;
    DXGI_SWAP_CHAIN_DESC description{};
    if (FAILED(Native(state).source_swap_chain->GetDesc(&description)) ||
        description.OutputWindow != state.window) return true;
    if (device == nullptr || Native(state).device == nullptr) return true;
    if (device == Native(state).device) return false;
    Microsoft::WRL::ComPtr<IUnknown> current;
    Microsoft::WRL::ComPtr<IUnknown> selected;
    return FAILED(device->QueryInterface(IID_PPV_ARGS(&current))) ||
        FAILED(Native(state).device->QueryInterface(IID_PPV_ARGS(&selected))) ||
        current != selected;
}

enum class SwapChainRetargetResult { Rejected, Rebuild, Retargeted };

struct SwapChainTarget final {
    DXGI_SWAP_CHAIN_DESC description{};
    std::uint64_t area{};
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    EmbeddedD3D11RenderTarget render_target;
};

bool PrepareSwapChainTarget(
    EmbeddedState& state, IDXGISwapChain* candidate, SwapChainTarget& target) {
    if (target.description.BufferCount == 0 || target.area == 0) {
        ReportEmbeddedGate(state, "swap chain buffers or output window rejected", {}, "embedded overlay: ");
        return false;
    }
    if (FAILED(candidate->GetDevice(IID_PPV_ARGS(&target.device))) || target.device == nullptr) {
        ReportEmbeddedGate(state, "swap chain D3D11 device unavailable", {}, "embedded overlay: ");
        return false;
    }
    // Reject a bad candidate before tearing down a working renderer, including
    // candidates that would otherwise require a device/window rebuild.
    if (!target.render_target.Update(target.device.Get(), candidate)) {
        ReportEmbeddedGate(state, "swap chain render target unavailable", {}, "embedded overlay: ");
        return false;
    }
    return true;
}

SwapChainRetargetResult RetargetSwapChain(
    EmbeddedState& state, IDXGISwapChain* candidate, SwapChainTarget& target,
    Microsoft::WRL::ComPtr<IDXGISwapChain>& retired_source) {
    if (!PrepareSwapChainTarget(state, candidate, target)) return SwapChainRetargetResult::Rejected;
    Microsoft::WRL::ComPtr<IUnknown> current_identity;
    Microsoft::WRL::ComPtr<IUnknown> candidate_identity;
    if (Native(state).device == nullptr || target.description.OutputWindow != state.window ||
        FAILED(Native(state).device->QueryInterface(IID_PPV_ARGS(&current_identity))) ||
        FAILED(target.device.As(&candidate_identity)) || current_identity != candidate_identity) {
        return SwapChainRetargetResult::Rebuild;
    }
    // The window and device still own all UI resources. Rebind only the target
    // so accepting/reading the notice survives an ordinary chain replacement.
    target.render_target.Reset();
    ReleaseD3D11RenderTarget(state);
    retired_source = RetireSwapChain(state);
    SelectSwapChain(state, candidate);
    Native(state).render_target_format = target.description.BufferDesc.Format;
    state.selected_area = target.area;
    // The completed draw data still owns this UI generation. Replay checks the
    // new buffer dimensions and keeps the notice visible while plugins are busy.
    return SwapChainRetargetResult::Retargeted;
}

// Brings the overlay up on a swap chain owned by a D3D11 device.
//
// Far smaller than the D3D12 path because the immediate context is the entire
// submission model: no command queue to capture, no allocators, no fences, no
// resource barriers, and one render target view instead of a descriptor heap.
bool InitializeGraphicsD3D11(
    EmbeddedState& state, IDXGISwapChain* swap_chain, SwapChainTarget* prepared_target) {
    if (state.plugins == nullptr || state.quarantined_plugin_owner != nullptr ||
        !state.platform_ui_prepared) {
        ReportEmbeddedGate(state, "plugin host unavailable or quarantined");
        return false;
    }
    SwapChainTarget local_target;
    if (prepared_target == nullptr) {
        if (FAILED(swap_chain->GetDesc(&local_target.description))) {
            ReportEmbeddedGate(state, "swap chain description unavailable", DescribeSwapChainApi(swap_chain));
            return false;
        }
        local_target.area = ValidateOutputWindow(state, local_target.description.OutputWindow);
        if (!PrepareSwapChainTarget(state, swap_chain, local_target)) return false;
        prepared_target = &local_target;
    }
    if (state.platform_ui_initialized && !ReleaseGraphics(state, RendererLifecycle::Cold)) {
        return false;
    }
    state.renderer = RendererLifecycle::Discovering;
    const auto& description = prepared_target->description;
    ID3D11Device* const device = prepared_target->device.Get();
    device->AddRef();
    Native(state).device = device;
    device->GetImmediateContext(&Native(state).context);
    SelectSwapChain(state, swap_chain);
    state.window = description.OutputWindow;
    Native(state).render_target_format = description.BufferDesc.Format;
    state.selected_area = prepared_target->area;
    if (Native(state).context == nullptr) {
        ReportEmbeddedGate(state, "could not acquire the D3D11 immediate context");
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    Native(state).context_protection =
        std::make_shared<EmbeddedD3D11ContextProtection>(Native(state).context);
    if (!Native(state).context_protection->Available()) {
        ReportEmbeddedGate(state, "D3D11 immediate context does not support multithread protection");
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    const EmbeddedD3D11ContextProtection::Lock context_lock(Native(state).context_protection);
    // Candidate validation already acquired a view; consume that probe once.
    prepared_target->render_target.Reset();
    if (!InitializeHostImGui(state)) {
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    if (!ImGui_ImplDX11_Init(Native(state).device, Native(state).context)) {
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    Native(state).initialized = true;
    // A failed material backend keeps the solid, readable UI fallback.
    static_cast<void>(glass::InitializeRenderer(
        Native(state).device, Native(state).context));
    state.render_api = EmbeddedRenderApi::D3D11;
    return CompleteGraphicsInitialization(state,
        CreateDx11UiResourceRenderBackend(state, Native(state)));
}

bool InitializeGraphics(
    EmbeddedState& state, IDXGISwapChain* chain, SwapChainTarget* prepared) {
    return chain != nullptr && InitializeGraphicsD3D11(state, chain, prepared);
}

} // namespace

bool ReleaseGraphics(EmbeddedState& state, RendererLifecycle final_state, bool force_release) {
    state.completed_ui_frame = false;
    state.imgui_frame_skipped.store(false, std::memory_order_release);
    Native(state).last_source_present = {};
    state.renderer = final_state;
    // A failed owner drain retains the entire native generation for quarantine.
    if (!RetireHostUi(state, force_release)) return false;
    glass::ShutdownRenderer();
    if (Native(state).initialized) {
        ImGui_ImplDX11_Shutdown();
        Native(state).initialized = false;
    }
    ShutdownHostImGui(state);
    ReleaseD3D11RenderTarget(state);
    Native(state).context_protection.reset();
    Release(Native(state).context);
    Release(Native(state).device);
    state.render_api = EmbeddedRenderApi::None;
    RetireSwapChain(state).Reset();
    state.window = nullptr;
    Native(state).render_target_format = DXGI_FORMAT_UNKNOWN;
    state.selected_area = 0;
    return true;
}

void RenderEmbedded(EmbeddedState& host, IDXGISwapChain* swap_chain, UINT flags) {
    auto* const state = &host;
    if (state == nullptr || swap_chain == nullptr || (flags & DXGI_PRESENT_TEST) != 0) return;
    // Like retired_source below, released after every lock.
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    if (Native(*state).bridge_vtable.load(std::memory_order_acquire) != nullptr) {
        // OptiScaler presents its D3D12 output too, possibly from its own thread.
        // It can never be drawn on, so it must not compete for the render lock.
        if (FAILED(swap_chain->GetDevice(IID_PPV_ARGS(&device)))) return;
    }
    const bool sampled = state->performance.SampleRender();
    PerformanceTimer total_timer(
        state->performance, EmbeddedPerformanceStage::RenderTotal, sampled);
    // A proxy's final Release can reenter Resize hooks. Keep it alive until
    // every render/context/plugin lock in the inner scope has been released.
    Microsoft::WRL::ComPtr<IDXGISwapChain> retired_source;
    {
    const auto lock_started = sampled ? std::chrono::steady_clock::now()
                                      : std::chrono::steady_clock::time_point{};
    // A concurrent resize/teardown owns this frame. Let DXGI present the game
    // immediately rather than waiting for the overlay's lifecycle work.
    std::unique_lock render_lock(state->render_mutex, std::try_to_lock);
    if (!render_lock.owns_lock()) return;
    if (sampled) {
        state->performance.Record(
            EmbeddedPerformanceStage::RenderLockWait,
            std::chrono::steady_clock::now() - lock_started);
    }
    PerformanceTimer setup_timer(
        state->performance, EmbeddedPerformanceStage::RenderSetup, sampled);
    if (state->graphics_retirement_requested.load(std::memory_order_acquire)) return;
    const RendererLifecycle lifecycle = state->renderer.load();
    if (lifecycle == RendererLifecycle::ResizePending ||
        lifecycle == RendererLifecycle::Stopping || lifecycle == RendererLifecycle::Stopped) return;
    SwapChainTarget target;
    SwapChainTarget* prepared_target{};
    if (lifecycle == RendererLifecycle::Ready && Native(*state).source_swap_chain != swap_chain) {
        if (FAILED(swap_chain->GetDesc(&target.description))) return;
        target.area = ValidateOutputWindow(*state, target.description.OutputWindow);
        if (!PreferSwapChain(*state, target.description, target.area)) return;
        IDXGISwapChain* const previous_source = Native(*state).source_swap_chain;
        const auto result = RetargetSwapChain(
            *state, swap_chain, target, retired_source);
        if (result == SwapChainRetargetResult::Rejected) return;
        std::ostringstream transition;
        transition << "from=0x" << std::hex << reinterpret_cast<std::uintptr_t>(previous_source)
                   << " to=0x" << reinterpret_cast<std::uintptr_t>(swap_chain)
                   << std::dec << " area=" << target.area;
        ReportEmbeddedGate(*state,
            result == SwapChainRetargetResult::Retargeted
                ? "swap chain retargeted" : "swap chain rebuild required",
            transition.str(), "embedded overlay: ");
        if (result == SwapChainRetargetResult::Rebuild) {
            // Retain this reference even if teardown is deferred: the old
            // generation still owns its resources until its callbacks drain.
            if (Native(*state).source_swap_chain_owned) retired_source = Native(*state).source_swap_chain;
            if (!ReleaseGraphics(*state, RendererLifecycle::Cold)) return;
            prepared_target = &target;
        }
    } else if (lifecycle == RendererLifecycle::Ready && BorrowedSourceChanged(*state, device.Get())) {
        if (!ReleaseGraphics(*state, RendererLifecycle::Cold)) return;
    }
    if (state->renderer.load() != RendererLifecycle::Ready) {
        if (Native(*state).source_swap_chain_owned && Native(*state).source_swap_chain != swap_chain &&
            retired_source == nullptr) {
            retired_source = Native(*state).source_swap_chain;
        }
        if (!InitializeGraphics(*state, swap_chain, prepared_target)) return;
    }
    if (Native(*state).source_swap_chain != swap_chain) return;
    state->selected_presents.fetch_add(1, std::memory_order_relaxed);
    const EmbeddedD3D11ContextProtection::Lock context_lock(Native(*state).context_protection);

    // One lease covers resource preparation and drawing. When Game/Lifecycle
    // owns the gate, retain the completed UI instead of presenting a bare game
    // frame. No plugin callback, atlas rebuild or resource collection runs in
    // that path; their draw resources remain owned by this Render generation.
    const auto prepare_lock_started = sampled ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point{};
    // A lifecycle operation may own the plugin gate for an unbounded interval.
    // Every host skips or replays this frame instead of waiting on Present.
    std::unique_lock plugin_frame_lock(*state->plugin_mutex, std::try_to_lock);
    if (state->plugins == nullptr) return;
    if (!plugin_frame_lock.owns_lock()) {
        if (!state->completed_ui_frame ||
            ImGui::GetCurrentContext() != state->imgui_context ||
            Native(*state).context == nullptr) return;
        ImDrawData* const data = ImGui::GetDrawData();
        if (!HasOverlayDrawCommands(data)) return;
        if (!CreateD3D11RenderTarget(*state) || Native(*state).render_target.Get() == nullptr) {
            ReleaseD3D11RenderTarget(*state);
            return;
        }
        ID3D11Resource* resource{};
        Native(*state).render_target.Get()->GetResource(&resource);
        ID3D11Texture2D* texture{};
        const HRESULT queried = resource->QueryInterface(IID_PPV_ARGS(&texture));
        resource->Release();
        if (FAILED(queried)) {
            ReleaseD3D11RenderTarget(*state);
            return;
        }
        D3D11_TEXTURE2D_DESC replay_target{};
        texture->GetDesc(&replay_target);
        texture->Release();
        if (data->DisplaySize.x * data->FramebufferScale.x != replay_target.Width ||
            data->DisplaySize.y * data->FramebufferScale.y != replay_target.Height) {
            ReleaseD3D11RenderTarget(*state);
            return;
        }
        // Glass callbacks and their deque payloads belong to this completed
        // ImGui frame. Captures still read the current game's backbuffer.
        glass::RenderDrawData(Native(*state).context, data,
            Native(*state).render_target.Get());
        state->last_ui_vertices.store(data->TotalVtxCount, std::memory_order_relaxed);
        state->submitted_frames.fetch_add(1, std::memory_order_relaxed);
        ReleaseD3D11RenderTarget(*state);
        Native(*state).last_source_present = std::chrono::steady_clock::now();
        return;
    }
    // Preparation can retire textures or rebuild the atlas used by the old
    // draw data. It is no longer eligible for submission after this point.
    state->completed_ui_frame = false;
    if (sampled) {
        state->performance.Record(EmbeddedPerformanceStage::RenderPrepareLockWait,
            std::chrono::steady_clock::now() - prepare_lock_started);
    }

    setup_timer.Stop();
    const auto frame = DrawHostFrame(*state, sampled, 0, false, true);
    plugin_frame_lock.unlock();

    PerformanceTimer command_timer(
        state->performance, EmbeddedPerformanceStage::RenderCommands, sampled);
    if (Native(*state).context == nullptr) {
        static_cast<void>(ReleaseGraphics(*state, RendererLifecycle::DeviceLost));
        return;
    }
    ImDrawData* const draw_data = frame.draw_data;
    const bool draw = HasOverlayDrawCommands(draw_data);
    // Even an empty UI frame needs a usable target before it can keep this
    // chain selected; a failed GetBuffer must not renew its ownership timeout.
    const bool usable = draw ? CreateD3D11RenderTarget(*state) && Native(*state).render_target.Get() != nullptr
        : EmbeddedD3D11RenderTarget::Validate(Native(*state).device, Native(*state).source_swap_chain);
    if (!usable) {
        ReleaseD3D11RenderTarget(*state);
        state->completed_ui_frame = false;
        ReportEmbeddedGate(*state, "could not acquire the current D3D11 back buffer");
        return;
    }
    if (draw) {
        glass::RenderDrawData(Native(*state).context, draw_data,
            Native(*state).render_target.Get());
    }
    ReleaseD3D11RenderTarget(*state);
    state->completed_ui_frame = frame.completed;
    if (frame.completed) {
        state->last_ui_vertices.store(draw_data ? draw_data->TotalVtxCount : 0, std::memory_order_relaxed);
        state->submitted_frames.fetch_add(1, std::memory_order_relaxed);
    }
    Native(*state).last_source_present = std::chrono::steady_clock::now();
    command_timer.Stop();
    // Lifecycle mutations are submitted only after the render mutex and the
    // plugin draw lock have been released, so a slow reload cannot block
    // Resize/Present teardown.
    }
    retired_source.Reset();
}
bool PrepareEmbeddedResize(EmbeddedState& host, IDXGISwapChain* swap_chain) {
    auto* const state = &host;
    std::scoped_lock lock(state->render_mutex);
    if (Native(*state).source_swap_chain != swap_chain ||
        state->renderer.load() != RendererLifecycle::Ready) return false;
    state->completed_ui_frame = false;
    state->renderer = RendererLifecycle::ResizePending;
    // DXGI rejects ResizeBuffers while a view still references its backbuffer.
    ReleaseD3D11RenderTarget(*state);
    return true;
}

void CompleteEmbeddedResize(EmbeddedState& host, IDXGISwapChain* swap_chain) {
    auto* const state = &host;
    if (state == nullptr) return;
    std::scoped_lock lock(state->render_mutex);
    if (Native(*state).source_swap_chain != swap_chain ||
        state->renderer.load() != RendererLifecycle::ResizePending) return;
    // Recover the current buffer even when ResizeBuffers failed: DXGI retains
    // the old buffers on failure, and the overlay must keep drawing on them.
    if (CreateD3D11RenderTarget(*state)) {
        ReleaseD3D11RenderTarget(*state);
        Native(*state).last_source_present = std::chrono::steady_clock::now();
        state->renderer = RendererLifecycle::Ready;
        UpdateOutputArea(*state);
    } else {
        static_cast<void>(ReleaseGraphics(*state, RendererLifecycle::DeviceLost));
    }
}

void HandlePresentResult(EmbeddedState& host, IDXGISwapChain* swap_chain, HRESULT result) {
    if (result != DXGI_ERROR_DEVICE_REMOVED && result != DXGI_ERROR_DEVICE_RESET) return;
    auto* const state = &host;
    if (state == nullptr) return;
    std::scoped_lock lock(state->render_mutex);
    if (Native(*state).source_swap_chain == swap_chain) {
        static_cast<void>(ReleaseGraphics(*state, RendererLifecycle::DeviceLost));
    }
}

void Backend::Render(EmbeddedState& state, IDXGISwapChain* chain, UINT flags, void*, std::uintptr_t) {
    RenderEmbedded(state, chain, flags);
}
bool Backend::BeforeResize(EmbeddedState& state, IDXGISwapChain* chain, UINT, IUnknown* const*, bool) {
    return PrepareEmbeddedResize(state, chain);
}
void Backend::AfterResize(EmbeddedState& state, IDXGISwapChain* chain, bool affected, HRESULT) {
    if (affected) CompleteEmbeddedResize(state, chain);
}
void Backend::HandlePresentResult(EmbeddedState& state, IDXGISwapChain* chain, HRESULT result) {
    dx11::HandlePresentResult(state, chain, result);
}
bool Backend::ReleaseGraphics(EmbeddedState& state, RendererLifecycle lifecycle, bool force) {
    return dx11::ReleaseGraphics(state, lifecycle, force);
}
bool Backend::GraphicsActive(const EmbeddedState& state) const noexcept {
    return state.platform_ui_initialized || state.win32_initialized || native_.device != nullptr;
}
void Backend::NewFrame(EmbeddedState&) {
    ImGui_ImplDX11_NewFrame();
}
void Backend::PrepareDrawData(EmbeddedState&, ImDrawData* data) {
    glass::PrepareDrawData(data);
}
bool Backend::IsProxySwapChain(IDXGISwapChain* chain) const noexcept {
    void* const* const table = native_.bridge_vtable.load(std::memory_order_acquire);
    return chain != nullptr && table != nullptr && *reinterpret_cast<void* const* const*>(chain) == table;
}
std::shared_ptr<IEmbeddedRenderer> CreateDx11EmbeddedRenderer(Dx11RendererOptions options) {
    return std::make_shared<Backend>(options);
}

} // namespace render::dx11
ABC_NAMESPACE_END
