#pragma once

#include <abc/brand_config.hpp>
#include <Windows.h>
#include <winhttp.h>

#include <cstdint>
#include <optional>

ABC_NAMESPACE_BEGIN

// A chunked reply has no declared length. A malformed value is an error,
// since EOF alone would otherwise publish an incomplete file or document.
[[nodiscard]] inline bool QueryHttpContentLength(
    HINTERNET request, std::optional<std::uint64_t>& length) noexcept {
    ULONGLONG value{};
    DWORD size = sizeof(value);
    if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER64,
            WINHTTP_HEADER_NAME_BY_INDEX, &value, &size, WINHTTP_NO_HEADER_INDEX)) {
        length = value;
        return true;
    }
    const DWORD error = GetLastError();
    length.reset();
    return error == ERROR_WINHTTP_HEADER_NOT_FOUND;
}

ABC_NAMESPACE_END
