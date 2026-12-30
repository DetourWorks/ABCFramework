#include <abc/render/embedded_host.hpp>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace render {
namespace {
class AutomaticRenderer final : public IEmbeddedRenderer {
    std::shared_ptr<IEmbeddedRenderer> dx11_, dx12_;
    IEmbeddedRenderer *Backend(EmbeddedRenderApi api) const noexcept {
        return api == EmbeddedRenderApi::D3D11   ? dx11_.get()
               : api == EmbeddedRenderApi::D3D12 ? dx12_.get()
                                                 : nullptr;
    }
    EmbeddedRenderApi Detect(IDXGISwapChain *chain) const noexcept {
        if (!chain)
            return EmbeddedRenderApi::None;
        IUnknown *device{};
        const IID id12{
            0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}};
        const IID id11{
            0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
        if (dx12_ && SUCCEEDED(chain->GetDevice(id12, reinterpret_cast<void **>(&device))) &&
            device) {
            device->Release();
            return EmbeddedRenderApi::D3D12;
        }
        if (dx11_ && SUCCEEDED(chain->GetDevice(id11, reinterpret_cast<void **>(&device))) &&
            device) {
            device->Release();
            return EmbeddedRenderApi::D3D11;
        }
        return EmbeddedRenderApi::None;
    }
    IEmbeddedRenderer *Selected(const EmbeddedState &state) const noexcept {
        return Backend(state.render_api.load(std::memory_order_acquire));
    }

  public:
    AutomaticRenderer(std::shared_ptr<IEmbeddedRenderer> a, std::shared_ptr<IEmbeddedRenderer> b)
        : dx11_(std::move(a)), dx12_(std::move(b)) {}
    void *Data(EmbeddedRenderApi api) noexcept override {
        auto *backend = Backend(api);
        return backend ? backend->Data(api) : nullptr;
    }
    void AppendRenderEventFields(LogDetails &details) const override {
        if (dx12_)
            dx12_->AppendRenderEventFields(details);
    }
    bool InstallHooks(EmbeddedState &state) override {
        return (dx12_ && dx12_->InstallHooks(state)) ||
               (dx11_ && dx11_->InstallHooks(state));
    }
    void WorkerTick(EmbeddedState &state) override {
        if (dx12_)
            dx12_->WorkerTick(state);
        if (dx11_)
            dx11_->WorkerTick(state);
    }
    void ReleaseHookResources(EmbeddedState &state) noexcept override {
        if (dx12_)
            dx12_->ReleaseHookResources(state);
        if (dx11_)
            dx11_->ReleaseHookResources(state);
    }
    void Render(EmbeddedState &state, IDXGISwapChain *chain, UINT flags, void *submission,
                std::uintptr_t buffer) override {
        if ((flags & DXGI_PRESENT_TEST) != 0) return;
        IEmbeddedRenderer *next{};
        {
            std::unique_lock lock(state.render_mutex, std::try_to_lock);
            if (!lock.owns_lock() ||
                state.graphics_retirement_requested.load(std::memory_order_acquire))
                return;
            const auto lifecycle = state.renderer.load();
            if (lifecycle == RendererLifecycle::ResizePending ||
                lifecycle == RendererLifecycle::Stopping || lifecycle == RendererLifecycle::Stopped)
                return;
            auto *current = Selected(state);
            if (submission)
                next = dx12_.get();
            else if (chain && current && current->IsCurrentSource(chain))
                next = current;
            else
                next = Backend(Detect(chain));
            if (!next) return;
            if (current && current != next) {
                DXGI_SWAP_CHAIN_DESC description{};
                if (!chain || FAILED(chain->GetDesc(&description))) return;
                const auto candidate_area = ValidateOutputWindow(state, description.OutputWindow);
                if (!candidate_area ||
                    (state.window && IsWindow(state.window) && IsWindowVisible(state.window) &&
                     candidate_area <= state.selected_area + state.selected_area / 4))
                    return;
                if (!current->ReleaseGraphics(state, RendererLifecycle::Cold))
                    return;
            }
        }
        next->Render(state, chain, flags, submission, buffer);
    }
    bool BeforeResize(EmbeddedState &state, IDXGISwapChain *chain, UINT count,
                      IUnknown *const *queues, bool validate) override {
        // Only the current renderer owns buffers. It validates chain identity
        // under its render lock, including forwarded Present1 interfaces.
        auto *b = Selected(state);
        return chain && b && b->BeforeResize(state, chain, count, queues, validate);
    }
    void AfterResize(EmbeddedState &state, IDXGISwapChain *chain, bool affected,
                     HRESULT result) override {
        if (!affected || !chain) return;
        if (auto *b = Selected(state))
            b->AfterResize(state, chain, affected, result);
    }
    void FinishResizeEvidenceHandoff(EmbeddedState &state, IDXGISwapChain *chain,
                                     bool success) noexcept override {
        if (!success || !chain) return;
        if (auto *b = Selected(state))
            b->FinishResizeEvidenceHandoff(state, chain, success);
    }
    void HandlePresentResult(EmbeddedState &state, IDXGISwapChain *chain, HRESULT result) override {
        // A removed device can already be unavailable to GetDevice. Let
        // the owner compare the presenting chain with its retained source.
        if (!chain || (result != DXGI_ERROR_DEVICE_REMOVED && result != DXGI_ERROR_DEVICE_RESET))
            return;
        if (auto *b = Selected(state))
            b->HandlePresentResult(state, chain, result);
    }
    bool ReleaseGraphics(EmbeddedState &state, RendererLifecycle final, bool force) override {
        auto *selected = Selected(state);
        if (selected && !selected->ReleaseGraphics(state, final, force))
            return false;
        if (dx11_ && dx11_.get() != selected && dx11_->GraphicsActive(state) &&
            !dx11_->ReleaseGraphics(state, final, force))
            return false;
        if (dx12_ && dx12_.get() != selected && dx12_->GraphicsActive(state) &&
            !dx12_->ReleaseGraphics(state, final, force))
            return false;
        if (!selected && state.platform_ui_prepared && !RetireHostUi(state, force))
            return false;
        return true;
    }
    bool GraphicsActive(const EmbeddedState &state) const noexcept override {
        return (dx11_ && dx11_->GraphicsActive(state)) || (dx12_ && dx12_->GraphicsActive(state));
    }
    void NewFrame(EmbeddedState &state) override {
        if (auto *b = Selected(state))
            b->NewFrame(state);
    }
    void PrepareDrawData(EmbeddedState &state, ImDrawData *data) override {
        if (auto *b = Selected(state))
            b->PrepareDrawData(state, data);
    }
    bool IsProxySwapChain(IDXGISwapChain *chain) const noexcept override {
        return (dx11_ && dx11_->IsProxySwapChain(chain)) ||
               (dx12_ && dx12_->IsProxySwapChain(chain));
    }
};
} // namespace
std::shared_ptr<IEmbeddedRenderer> CreateAutomaticEmbeddedRenderer(
    std::shared_ptr<IEmbeddedRenderer> dx11, std::shared_ptr<IEmbeddedRenderer> dx12) {
    return std::make_shared<AutomaticRenderer>(std::move(dx11), std::move(dx12));
}
} // namespace render
ABC_NAMESPACE_END
