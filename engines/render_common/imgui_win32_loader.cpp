#include <abc/imgui_win32_loader.hpp>

ABC_NAMESPACE_BEGIN
namespace {
INIT_ONCE g_dpi_once = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_gamepad_once = INIT_ONCE_STATIC_INIT;

void PrepareDependency(const char* name) noexcept {
    const HMODULE loaded = LoadLibraryA(name);
    if (!loaded) return;
    HMODULE pinned{};
    static_cast<void>(GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCSTR>(loaded), &pinned));
    // The pin and the initial reference are process-owned. Vendor references
    // acquired later are separate and can still be balanced by FreeLibrary.
}
BOOL CALLBACK PrepareDpi(PINIT_ONCE, PVOID, PVOID*) noexcept {
    PrepareDependency("user32.dll");
    PrepareDependency("shcore.dll");
    return TRUE;
}
BOOL CALLBACK PrepareGamepad(PINIT_ONCE, PVOID, PVOID*) noexcept {
    // Match the unmodified vendor backend's selection priority.
    constexpr const char* names[]{"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll", "xinput1_2.dll", "xinput1_1.dll"};
    for (const auto* name : names) {
        const HMODULE loaded = LoadLibraryA(name);
        if (!loaded) continue;
        HMODULE pinned{};
        static_cast<void>(GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCSTR>(loaded), &pinned));
        break;
    }
    return TRUE;
}
}
void PrepareImGuiWin32Dependencies(bool include_gamepad) noexcept {
    static_cast<void>(InitOnceExecuteOnce(&g_dpi_once, PrepareDpi, nullptr, nullptr));
    if (include_gamepad)
        static_cast<void>(InitOnceExecuteOnce(&g_gamepad_once, PrepareGamepad, nullptr, nullptr));
}
ABC_NAMESPACE_END

extern "C" HMODULE WINAPI ABC_BRAND_SYMBOL(ImguiWin32LoadLibraryA)(LPCSTR name) noexcept {
    if (!name) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const HMODULE loaded = GetModuleHandleA(name);
    if (!loaded) return nullptr;
    HMODULE reference{};
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCSTR>(loaded), &reference)) return nullptr;
    return reference;
}

// The Windows header marks LoadLibraryA dllimport. Renaming the declaration
// therefore makes stock ImGui call this pointer symbol on Windows x64.
extern "C" {
HMODULE (WINAPI* ABC_DETAIL_CONCAT(__imp_, ABC_BRAND_SYMBOL(ImguiWin32LoadLibraryA)))(LPCSTR) =
    ABC_BRAND_SYMBOL(ImguiWin32LoadLibraryA);
}
