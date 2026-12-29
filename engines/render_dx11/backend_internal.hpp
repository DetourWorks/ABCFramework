#pragma once

#include <abc/render/dx11/backend.hpp>
#include <abc/render/dx11/render_state.hpp>

ABC_NAMESPACE_BEGIN
namespace render::dx11 {

inline RenderState& Native(EmbeddedState& state) noexcept {
    return *static_cast<RenderState*>(state.backend->Data(EmbeddedRenderApi::D3D11));
}

inline const RenderState& Native(const EmbeddedState& state) noexcept {
    return *static_cast<const RenderState*>(state.backend->Data(EmbeddedRenderApi::D3D11));
}

class Backend final : public IEmbeddedRenderer {
public:
    explicit Backend(Dx11RendererOptions options) noexcept {
        native_.proxy_swap_chain_support = options.proxy_swap_chain_support;
    }
    void* Data(EmbeddedRenderApi api) noexcept override {
        return api == EmbeddedRenderApi::D3D11 ? &native_ : nullptr;
    }
    bool InstallHooks(EmbeddedState&) override;
    void WorkerTick(EmbeddedState&) override;
    void ReleaseHookResources(EmbeddedState&) noexcept override;
    bool IsCurrentSource(IDXGISwapChain*) const noexcept override;
    void Render(EmbeddedState&, IDXGISwapChain*, UINT, void*, std::uintptr_t) override;
    bool BeforeResize(EmbeddedState&, IDXGISwapChain*, UINT, IUnknown* const*, bool) override;
    void AfterResize(EmbeddedState&, IDXGISwapChain*, bool, HRESULT) override;
    void FinishResizeEvidenceHandoff(EmbeddedState&, IDXGISwapChain*, bool) noexcept override;
    void HandlePresentResult(EmbeddedState&, IDXGISwapChain*, HRESULT) override;
    bool ReleaseGraphics(EmbeddedState&, RendererLifecycle, bool) override;
    bool GraphicsActive(const EmbeddedState&) const noexcept override;
    void NewFrame(EmbeddedState&) override;
    void PrepareDrawData(EmbeddedState&, ImDrawData*) override;
    bool IsProxySwapChain(IDXGISwapChain*) const noexcept override;
private:
    RenderState native_;
};

bool ReleaseGraphics(EmbeddedState&, RendererLifecycle, bool force = false);

} // namespace render::dx11
ABC_NAMESPACE_END
