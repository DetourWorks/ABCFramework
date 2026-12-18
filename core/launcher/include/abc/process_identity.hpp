#include <abc/brand_config.hpp>
#pragma once

#include "abc/obfuscated_literal.hpp"

#include <Windows.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

ABC_NAMESPACE_BEGIN

inline std::wstring HexToken(std::uint64_t value, std::size_t digits) {
    static constexpr wchar_t kDigits[] = L"0123456789abcdef";
    std::wstring token(digits, L'0');
    const std::size_t limit = digits < 16 ? digits : 16;
    for (std::size_t index = 0; index < limit; ++index) {
        token[digits - 1 - index] = kDigits[(value >> (index * 4)) & 0xfu];
    }
    return token;
}

inline std::filesystem::path ProcessImagePath() {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return {};
    path.resize(length);
    return std::filesystem::path(path);
}

inline std::uint64_t ProcessEntropy() {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<std::uint64_t>(counter.QuadPart) ^
        static_cast<std::uint64_t>(GetTickCount64()) ^
        (static_cast<std::uint64_t>(GetCurrentProcessId()) << 17) ^
        reinterpret_cast<std::uintptr_t>(&ProcessEntropy);
}

ABC_NAMESPACE_END
