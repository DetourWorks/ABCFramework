#include <abc/brand_config.hpp>
#include "abc/plugin_config_watcher.hpp"

#include "plugin_directory_entries.hpp"

#include <algorithm>
#include <utility>

ABC_NAMESPACE_BEGIN

PluginConfigFileWatcher::PluginConfigFileWatcher(
    std::filesystem::path directory,
    std::filesystem::path file_name,
    PluginConfigWatcherOptions options)
    : directory_(file_name.has_parent_path() ? (directory / file_name).parent_path()
                                             : std::move(directory)),
      file_name_(directory_ / file_name.filename()),
      options_(options) {}

PluginConfigFileWatcher::~PluginConfigFileWatcher() { Stop(); }

PluginConfigFileWatcher::FileStamp PluginConfigFileWatcher::Signature() const {
    // Query one name without holding the publisher's destination open. SDK
    // 22621 lacks the declaration, and older systems still need the directory path.
    using QueryByName = BOOL(WINAPI*)(PCWSTR, int, PVOID, ULONG);
    constexpr int file_stat_by_name = 0;  // FileStatByNameInfo
    struct FileStat {  // FILE_STAT_INFORMATION
        LARGE_INTEGER id, created, accessed, written, changed, allocated, size;
        ULONG attributes, reparse_tag, links, access;
    } info{};
    const auto query = reinterpret_cast<QueryByName>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetFileInformationByName"));
    if (query && query(file_name_.c_str(), file_stat_by_name, &info, sizeof(info))) {
        if (info.attributes & FILE_ATTRIBUTE_DIRECTORY) return {};
        return {static_cast<std::uint64_t>(info.size.QuadPart),
            static_cast<std::uint64_t>(info.written.QuadPart),
            static_cast<std::uint64_t>(info.changed.QuadPart),
            static_cast<std::uint64_t>(info.id.QuadPart)};
    }
    if (query && GetLastError() == ERROR_FILE_NOT_FOUND) return {};

    FileStamp stamp{};
    const auto& path = file_name_.native();
    const auto target = std::wstring_view(path).substr(path.find_last_of(L"\\/") + 1);
    detail::VisitPluginDirectory(directory_,
        [&](std::wstring_view name, const FILE_ID_BOTH_DIR_INFO& file) {
            if (name.size() != target.size() || CompareStringOrdinal(name.data(),
                    static_cast<int>(name.size()), target.data(),
                    static_cast<int>(target.size()), TRUE) != CSTR_EQUAL) {
                return true;
            }
            if (file.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
            stamp = {static_cast<std::uint64_t>(file.EndOfFile.QuadPart),
                static_cast<std::uint64_t>(file.LastWriteTime.QuadPart),
                static_cast<std::uint64_t>(file.ChangeTime.QuadPart),
                static_cast<std::uint64_t>(file.FileId.QuadPart)};
            return false;
        });
    return stamp;
}

bool PluginConfigFileWatcher::Start(Callback callback) {
    std::scoped_lock lock(mutex_);
    if (worker_.joinable() || !callback) return false;
    const HANDLE change = FindFirstChangeNotificationW(
        directory_.c_str(), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE |
            FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION);
    if (change == INVALID_HANDLE_VALUE) return false;
    detail::DirectoryWatch watch(change);
    if (!watch.stop) return false;
    try {
        last_signature_ = Signature();
        callback_ = std::move(callback);
        worker_ = std::jthread([this, watch = std::move(watch)](std::stop_token token) mutable {
            Run(token, &watch);
        });
    } catch (...) {
        callback_ = {};
        return false;
    }
    return true;
}

void PluginConfigFileWatcher::Stop() noexcept {
    Callback retired;
    std::jthread worker;
    {
        std::scoped_lock lock(mutex_);
        if (!worker_.joinable()) return;
        worker_.request_stop();
        worker = std::move(worker_);
        // A new watch can start while the previous callback finishes.
        retired.swap(callback_);
    }
    worker.join();
}

bool PluginConfigFileWatcher::Running() const noexcept {
    std::scoped_lock lock(mutex_);
    return worker_.joinable();
}

void PluginConfigFileWatcher::ResetBaseline() noexcept {
    std::scoped_lock lock(mutex_);
    last_signature_ = Signature();
}

void PluginConfigFileWatcher::Run(std::stop_token stop_token, void* watch_state) {
    const auto& watch = *static_cast<const detail::DirectoryWatch*>(watch_state);
    const HANDLE change = watch.change.get();
    const HANDLE stop_event = watch.stop.get();
    std::stop_callback stop_callback(stop_token, [stop_event] {
        static_cast<void>(SetEvent(stop_event));
    });
    const HANDLE events[]{stop_event, change};
    const auto wait_timeout = [](const Clock::duration remaining) {
        if (remaining <= Clock::duration::zero()) return DWORD{};
        const auto rounded =
            std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
        return static_cast<DWORD>((std::min)(
            rounded, static_cast<std::int64_t>(INFINITE - 1)));
    };
    const auto debounce = (std::max)(options_.debounce, std::chrono::milliseconds::zero());
    auto deadline = Clock::time_point::max();
    FileStamp candidate{};
    for (;;) {
        const auto timeout = deadline == Clock::time_point::max()
            ? INFINITE : wait_timeout(deadline - Clock::now());
        const DWORD signaled = WaitForMultipleObjects(2, events, FALSE, timeout);
        if (signaled == WAIT_OBJECT_0 + 1) {
            // Re-arm before sampling so an overlapping publication is observed.
            if (FindNextChangeNotification(change) == FALSE) break;
        } else if (signaled != WAIT_TIMEOUT) {
            break;
        }
        Callback callback;
        {
            std::scoped_lock lock(mutex_);
            if (stop_token.stop_requested()) break;
            const auto signature = Signature();
            if (signature == last_signature_) {
                deadline = Clock::time_point::max();
                continue;
            }
            // A sibling may be written continuously. Only a new target stamp
            // restarts the settling period, even when the event stays signaled.
            const auto now = Clock::now();
            if (deadline == Clock::time_point::max() || signature != candidate) {
                candidate = signature;
                deadline = now + debounce;
            }
            if (now < deadline) continue;
            // An editor may keep the published name open after replacing it.
            // Closing that handle need not signal another directory change.
            if (signature != FileStamp{}) {
                const HANDLE file = CreateFileW(file_name_.c_str(), GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
                else if (GetLastError() == ERROR_SHARING_VIOLATION) {
                    deadline = now + (std::max)(debounce, std::chrono::milliseconds(10));
                    continue;
                }
            }
            deadline = Clock::time_point::max();
            last_signature_ = signature;
            callback = callback_;
        }
        if (callback) callback();
    }
}

ABC_NAMESPACE_END
