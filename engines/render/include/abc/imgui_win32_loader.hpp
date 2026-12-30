#pragma once
#include <abc/brand_config.hpp>
#include <Windows.h>

ABC_NAMESPACE_BEGIN
// Lifecycle/Worker prepares the vendor backend's dependencies before Present.
// Process-owned pins keep them available across ImGui device/context rebuilds.
void PrepareImGuiWin32Dependencies(bool include_gamepad = true) noexcept;
ABC_NAMESPACE_END

extern "C" HMODULE WINAPI ABC_BRAND_SYMBOL(ImguiWin32LoadLibraryA)(LPCSTR name) noexcept;
