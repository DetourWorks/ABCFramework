#pragma once
#include <abc/brand_config.hpp>
#include <Windows.h>
#include <d3d11.h>

extern "C" HRESULT WINAPI ABC_BRAND_SYMBOL(ImguiD3DCompile)(
    LPCVOID source, SIZE_T source_size, LPCSTR source_name,
    const D3D_SHADER_MACRO* defines, ID3DInclude* include,
    LPCSTR entry_point, LPCSTR target, UINT flags1, UINT flags2,
    ID3DBlob** code, ID3DBlob** errors) noexcept;
