#pragma once

#include <abc/brand_config.hpp>
#include <Windows.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN

[[nodiscard]] inline bool IsMenuKeyValid(const std::uint32_t key) noexcept {
    if (key == 0 || key > 0xff || key == VK_ESCAPE ||
        (key >= VK_LBUTTON && key <= VK_XBUTTON2)) {
        return false;
    }
    return key != VK_SHIFT && key != VK_CONTROL && key != VK_MENU &&
        key != VK_LCONTROL &&
        key != VK_RCONTROL && key != VK_LMENU && key != VK_RMENU;
}

// Startup and the settings page must use the same shortcuts, including
// when the user has edited the INI outside the application.
struct MenuKeyOverrides final {
    std::optional<std::uint32_t> toggle;
    std::optional<std::uint32_t> hide_all;

    explicit MenuKeyOverrides(const std::filesystem::path& path) noexcept
        : toggle(Read(path, L"ToggleKey")), hide_all(Read(path, L"HideAllKey")) {}

    void Apply(std::uint32_t& menu, std::uint32_t& hide) const noexcept {
        if (toggle) menu = *toggle;
        if (hide_all) hide = *hide_all;
        if (menu != hide) return;
        // Keep the explicit binding, preferring the menu if both conflict.
        if (toggle) hide = menu == VK_DELETE ? VK_INSERT : VK_DELETE;
        else if (hide_all) menu = hide == VK_INSERT ? VK_DELETE : VK_INSERT;
    }

private:
    static std::optional<std::uint32_t> Read(
        const std::filesystem::path& path, const wchar_t* key) noexcept {
        std::array<wchar_t, 32> buffer{};
        const auto length = GetPrivateProfileStringW(
            L"Platform", key, L"", buffer.data(), static_cast<DWORD>(buffer.size()), path.c_str());
        if (length == 0 || length == buffer.size() - 1) return std::nullopt;
        std::uint32_t value{};
        for (const wchar_t character : std::wstring_view(buffer.data(), length)) {
            if (character < L'0' || character > L'9') return std::nullopt;
            value = value * 10U + static_cast<std::uint32_t>(character - L'0');
            if (value > 0xffU) return std::nullopt;
        }
        return IsMenuKeyValid(value) ? std::optional<std::uint32_t>(value) : std::nullopt;
    }
};

[[nodiscard]] inline bool IsExtendedVirtualKey(const std::uint32_t key) noexcept {
    switch (key) {
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
    case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
    case VK_INSERT: case VK_DELETE: case VK_RCONTROL: case VK_RMENU:
    case VK_NUMLOCK: case VK_DIVIDE:
    case VK_LWIN: case VK_RWIN: case VK_APPS:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] inline LONG VirtualKeyNameLParam(const std::uint32_t key) noexcept {
    const UINT scan_code = MapVirtualKeyW(key, MAPVK_VK_TO_VSC);
    LONG parameter = static_cast<LONG>((scan_code & 0xFFU) << 16U);
    if (IsExtendedVirtualKey(key)) parameter |= 1L << 24;
    return parameter;
}

[[nodiscard]] inline std::optional<std::string> ResolveVirtualKeyNameUtf8(
    const std::uint32_t key) {
    wchar_t buffer[64]{};
    if (GetKeyNameTextW(VirtualKeyNameLParam(key), buffer,
            static_cast<int>(std::size(buffer))) <= 0) {
        return std::nullopt;
    }
    const int size = WideCharToMultiByte(
        CP_UTF8, 0, buffer, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) return std::nullopt;
    std::string result(static_cast<std::size_t>(size), '\0');
    static_cast<void>(WideCharToMultiByte(
        CP_UTF8, 0, buffer, -1, result.data(), size, nullptr, nullptr));
    result.pop_back();
    return result;
}

ABC_NAMESPACE_END
