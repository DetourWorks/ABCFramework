#pragma once
#include <abc/brand_config.hpp>

#include <Windows.h>

#include <filesystem>
#include <system_error>

ABC_NAMESPACE_BEGIN

// On Windows a reader can briefly hold the destination without FILE_SHARE_DELETE.
// Only retry those rename conflicts. Never remove the destination to make room.
inline void MoveFileWithSharingRetry(
    const std::filesystem::path& from, const std::filesystem::path& to,
    std::error_code& error, DWORD flags = 0) noexcept {
    for (unsigned attempt = 0; ; ++attempt) {
        if (MoveFileExW(from.c_str(), to.c_str(), flags)) {
            error.clear();
            return;
        }
        const DWORD code = GetLastError();
        if (attempt == 3 || (code != ERROR_SHARING_VIOLATION && code != ERROR_ACCESS_DENIED)) {
            error.assign(static_cast<int>(code), std::system_category());
            return;
        }
        Sleep(8u << attempt);
    }
}

ABC_NAMESPACE_END
