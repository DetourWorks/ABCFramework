#pragma once

#include <abc/render/dx11/interop.hpp>
#include <dxgi1_4.h>
#include <atomic>
#include <chrono>
#include <cstdint>

ABC_NAMESPACE_BEGIN
namespace render::dx11 {

struct RenderState final {
    ID3D11Device* device{};
    ID3D11DeviceContext* context{};
    bool initialized{};
    std::shared_ptr<EmbeddedD3D11ContextProtection> context_protection;
    EmbeddedD3D11RenderTarget render_target;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> host_font_view;
    IDXGISwapChain* source_swap_chain{};
    bool source_swap_chain_owned{};
    DXGI_FORMAT render_target_format{DXGI_FORMAT_UNKNOWN};
    std::chrono::steady_clock::time_point last_source_present{};
    std::atomic<void* const*> bridge_vtable{};
    HMODULE bridge_module{};
    bool proxy_swap_chain_support{};
    bool dxgi_deferred{};
    std::uint64_t probe_presents{}, probe_ticks{};
    std::chrono::steady_clock::time_point probe_no_clock{};
};

} // namespace render::dx11
ABC_NAMESPACE_END
