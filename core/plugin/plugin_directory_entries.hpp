#pragma once

#include <abc/brand_config.hpp>
#include <Windows.h>

#include <filesystem>
#include <memory>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace detail {

// Acquire both events before reporting a successful start. The worker owns
// them until its stop callback has been unregistered, including early exit.
struct DirectoryWatch {
    explicit DirectoryWatch(HANDLE notification) noexcept
        : change(notification, FindCloseChangeNotification),
          stop(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle) {}

    std::unique_ptr<void, decltype(&FindCloseChangeNotification)> change;
    std::unique_ptr<void, decltype(&CloseHandle)> stop;
};

// Read names, timestamps and file IDs from the directory. Even an attributes-only
// handle on the destination can block a simultaneous MoveFileEx replacement.
template<class Visitor>
DWORD VisitPluginDirectory(const std::filesystem::path& directory, Visitor visit) {
    const HANDLE raw = CreateFileW(directory.c_str(), FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return GetLastError();
    const std::unique_ptr<void, decltype(&CloseHandle)> handle(raw, CloseHandle);
    alignas(FILE_ID_BOTH_DIR_INFO) unsigned char buffer[16 * 1024];
    while (GetFileInformationByHandleEx(raw, FileIdBothDirectoryInfo, buffer, sizeof(buffer))) {
        DWORD offset{};
        for (;;) {
            const auto& file = *reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(buffer + offset);
            const std::wstring_view name(file.FileName, file.FileNameLength / sizeof(wchar_t));
            if (name != L"." && name != L".." && !visit(name, file)) return ERROR_SUCCESS;
            if (!file.NextEntryOffset) break;
            offset += file.NextEntryOffset;
        }
    }
    const DWORD error = GetLastError();
    return error == ERROR_NO_MORE_FILES ? ERROR_SUCCESS : error;
}

}  // namespace detail
ABC_NAMESPACE_END
