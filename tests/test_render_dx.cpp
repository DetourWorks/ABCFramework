#include "test_harness.hpp"

#include <abc/render/embedded_host.hpp>
#include <abc/render/embedded_ime.hpp>

#if ABC_TEST_HAS_DX11
#include <abc/render/dx11/ui_resource_backend.hpp>
#include <d3d11.h>
#endif

#if ABC_TEST_HAS_DX12
#include <abc/render/dx12/shader_resource_descriptor_allocator.hpp>
#include <d3d12.h>
#endif

#include <Windows.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>

namespace {
using namespace abc;
using namespace abc_test;
using Microsoft::WRL::ComPtr;

ABC_TEST(embedded_ime_context_lifecycle) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AbcTestImeWindow";
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
        0, 0, 128, 128, nullptr, nullptr, wc.hInstance, nullptr);
    REQUIRE(hwnd != nullptr);

    render::EmbeddedImeContext ime;
    REQUIRE(ime.Initialize(hwnd, L"AbcTest.EmbeddedIme.Update.v1"));
    ime.Request(true, {16, 24});
    static_cast<void>(ime.Apply(true));
    LRESULT lr = 0;
    static_cast<void>(ime.HandleMessage(WM_IME_SETCONTEXT, 1, 0, lr));
    ime.Reset();

    DestroyWindow(hwnd);
}

#if ABC_TEST_HAS_DX11
ABC_TEST(dx11_warp_rgba_texture_creation) {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL level{};
    const HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &device, &level, &context);
    REQUIRE(SUCCEEDED(hr) && device != nullptr && context != nullptr);

    std::array<std::uint8_t, 4 * 4 * 4> rgba{};
    for (std::size_t i = 0; i < 16; ++i) {
        rgba[i * 4 + 0] = 0x10;
        rgba[i * 4 + 1] = 0x80;
        rgba[i * 4 + 2] = 0xF0;
        rgba[i * 4 + 3] = 0xFF;
    }

    render::dx11::Texture tex{};
    REQUIRE(render::dx11::CreateRgbaTexture(device.Get(), tex, 4, 4, rgba.data()));
    REQUIRE(tex.texture != nullptr && tex.view != nullptr);

    D3D11_TEXTURE2D_DESC desc{};
    tex.texture->GetDesc(&desc);
    REQUIRE(desc.Width == 4 && desc.Height == 4 && desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM);
}
#endif

#if ABC_TEST_HAS_DX12
ABC_TEST(dx12_warp_descriptor_allocator_lifecycle) {
    ComPtr<IDXGIFactory4> factory;
    REQUIRE(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
    ComPtr<IDXGIAdapter> warp;
    REQUIRE(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))));

    ComPtr<ID3D12Device> device;
    REQUIRE(SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));

    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 8;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> heap;
    REQUIRE(SUCCEEDED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap))));

    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    render::dx12::ShaderResourceDescriptorAllocator alloc;
    REQUIRE(alloc.Configure(
        heap->GetCPUDescriptorHandleForHeapStart(),
        heap->GetGPUDescriptorHandleForHeapStart(),
        inc, 8));
    REQUIRE(alloc.Capacity() == 8 && alloc.Available() == 8);

    D3D12_CPU_DESCRIPTOR_HANDLE r_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE r_gpu{};
    REQUIRE(alloc.AllocateReserved(&r_cpu, &r_gpu));
    REQUIRE(alloc.Available() == 7);
    REQUIRE(alloc.Free(r_cpu, r_gpu));
    REQUIRE(alloc.IsAllocated(r_cpu, r_gpu));
    REQUIRE(alloc.Available() == 7);

    D3D12_CPU_DESCRIPTOR_HANDLE n_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE n_gpu{};
    REQUIRE(alloc.Allocate(&n_cpu, &n_gpu));
    REQUIRE(n_cpu.ptr != r_cpu.ptr && alloc.Available() == 6);
    REQUIRE(alloc.Free(n_cpu, n_gpu));
    REQUIRE(!alloc.IsAllocated(n_cpu, n_gpu) && alloc.Available() == 7);

    alloc.ReleaseReserved();
    REQUIRE(alloc.Available() == 8);
}
#endif

}  // namespace

ABC_TEST_MAIN()
