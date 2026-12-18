#pragma once

#include <abc/brand_config.hpp>
#include <d3d11_4.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <memory>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace render::dx11 {

// Present may run on a frame-generation thread while the game is using its
// immediate context. Keep the entire overlay save/draw/restore sequence atomic
// with respect to those calls, not just with respect to other overlay frames.
class EmbeddedD3D11ContextProtection final {
public:
    explicit EmbeddedD3D11ContextProtection(ID3D11DeviceContext* context) noexcept {
        if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&multithread_)))) {
            previously_protected_ = multithread_->SetMultithreadProtected(TRUE);
        }
    }
    ~EmbeddedD3D11ContextProtection() {
        if (multithread_ != nullptr && !previously_protected_) {
            multithread_->SetMultithreadProtected(FALSE);
        }
    }
    EmbeddedD3D11ContextProtection(const EmbeddedD3D11ContextProtection&) = delete;
    EmbeddedD3D11ContextProtection& operator=(const EmbeddedD3D11ContextProtection&) = delete;
    [[nodiscard]] bool Available() const noexcept { return multithread_ != nullptr; }

    class Lock final {
    public:
        explicit Lock(std::shared_ptr<EmbeddedD3D11ContextProtection> owner) noexcept
            : owner_(std::move(owner)) {
            owner_->multithread_->Enter();
        }
        ~Lock() { owner_->multithread_->Leave(); }
        Lock(const Lock&) = delete;
        Lock& operator=(const Lock&) = delete;

    private:
        // Teardown during a failed frame must not disable protection before Leave.
        std::shared_ptr<EmbeddedD3D11ContextProtection> owner_;
    };

private:
    Microsoft::WRL::ComPtr<ID3D11Multithread> multithread_;
    BOOL previously_protected_{};
};

class EmbeddedD3D11RenderTarget final {
public:
    // Empty frames still validate the proxy's current buffer. A null output
    // asks D3D11 to validate the default view without allocating one.
    [[nodiscard]] static bool Validate(ID3D11Device* device, IDXGISwapChain* swap_chain) noexcept {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> buffer;
        return SUCCEEDED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&buffer))) &&
            SUCCEEDED(device->CreateRenderTargetView(buffer.Get(), nullptr, nullptr));
    }

    [[nodiscard]] bool Update(ID3D11Device* device, IDXGISwapChain* swap_chain) noexcept {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> buffer;
        // Keep the proxy's own GetBuffer contract. Do not unwrap the swap chain
        // or substitute GetCurrentBackBufferIndex (which is a D3D12 convention).
        if (FAILED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&buffer)))) {
            Reset();
            return false;
        }
        if (buffer_ == buffer && view_ != nullptr) return true;
        Reset();
        if (FAILED(device->CreateRenderTargetView(buffer.Get(), nullptr, &view_))) return false;
        buffer_ = std::move(buffer);
        return true;
    }
    void Reset() noexcept {
        view_.Reset();
        buffer_.Reset();
    }
    [[nodiscard]] ID3D11RenderTargetView* Get() const noexcept { return view_.Get(); }

private:
    // A proxy can replace its logical buffer without forwarding ResizeBuffers.
    // Reuse the view only while GetBuffer still returns that same resource.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> buffer_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> view_;
};

} // namespace render::dx11
ABC_NAMESPACE_END
