// ImGui device objects use prepared bytecode; this path imports no runtime HLSL compiler.
#include <abc/brand_config.hpp>
#include <Windows.h>

#include <d3d11.h>

#include <atomic>
#include <cstring>
#include <new>

#include "abc/shaders/kImguiDx11Ps.h"
#include "abc/shaders/kImguiDx11Vs.h"
#if defined(ABC_RENDER_ENABLE_DX12) && ABC_RENDER_ENABLE_DX12
#include "abc/shaders/kImguiDx12Ps.h"
#include "abc/shaders/kImguiDx12Vs.h"
#endif

namespace {

// Minimal ID3DBlob over the ahead-of-time bytecode, which lives for the process lifetime.
// It holds the pointer instead of copying the bytes: the compile entry point is noexcept, and
// a failing std::vector allocation there would terminate the process.
class ShaderBlob final : public ID3DBlob {
public:
    ShaderBlob(const BYTE* data, const SIZE_T size) noexcept : data_(data), size_(size) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID interface_id, void** object) override {
        if (object == nullptr) return E_POINTER;
        if (interface_id == __uuidof(IUnknown) || interface_id == __uuidof(ID3DBlob)) {
            *object = static_cast<ID3DBlob*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = --references_;
        if (remaining == 0) delete this;
        return remaining;
    }
    LPVOID STDMETHODCALLTYPE GetBufferPointer() override {
        return const_cast<BYTE*>(data_);
    }
    SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return size_; }

private:
    ~ShaderBlob() = default;
    const BYTE* data_;
    SIZE_T size_;
    std::atomic<ULONG> references_{1};
};

}  // namespace

extern "C" HRESULT WINAPI ABC_BRAND_SYMBOL(ImguiD3DCompile)(
    LPCVOID /*source*/, SIZE_T /*source_size*/, LPCSTR /*source_name*/,
    const D3D_SHADER_MACRO* /*defines*/, ID3DInclude* /*include*/,
    LPCSTR /*entry_point*/, LPCSTR target, UINT /*flags1*/, UINT /*flags2*/,
    ID3DBlob** code, ID3DBlob** errors) noexcept {
    if (errors != nullptr) *errors = nullptr;
    if (code == nullptr || target == nullptr) return E_INVALIDARG;
    *code = nullptr;

    const BYTE* bytecode{};
    SIZE_T size{};
    if (std::strcmp(target, "vs_4_0") == 0) {
        bytecode = kImguiDx11Vs;
        size = sizeof(kImguiDx11Vs);
    } else if (std::strcmp(target, "ps_4_0") == 0) {
        bytecode = kImguiDx11Ps;
        size = sizeof(kImguiDx11Ps);
#if defined(ABC_RENDER_ENABLE_DX12) && ABC_RENDER_ENABLE_DX12
    } else if (std::strcmp(target, "vs_5_0") == 0) {
        bytecode = kImguiDx12Vs;
        size = sizeof(kImguiDx12Vs);
    } else if (std::strcmp(target, "ps_5_0") == 0) {
        bytecode = kImguiDx12Ps;
        size = sizeof(kImguiDx12Ps);
#endif
    } else {
        return E_INVALIDARG;
    }

    auto* blob = new (std::nothrow) ShaderBlob(bytecode, size);
    if (blob == nullptr) return E_OUTOFMEMORY;
    *code = blob;
    return S_OK;
}

extern "C" {
decltype(&ABC_BRAND_SYMBOL(ImguiD3DCompile))
    ABC_DETAIL_CONCAT(__imp_, ABC_BRAND_SYMBOL(ImguiD3DCompile)) =
        ABC_BRAND_SYMBOL(ImguiD3DCompile);
}
