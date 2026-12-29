#include <abc/brand_config.hpp>
#include "abc/plugin_shadow_store.hpp"

#include "abc/plugin_package.hpp"
#include "plugin_manifest_file.hpp"
#include "abc/structured_logger.hpp"

#include <Windows.h>

#include <algorithm>
#include <future>
#include <new>
#include <system_error>
#include <utility>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace {

constexpr std::wstring_view kCacheOwnerFile{L".owner.lock"};

class CacheHandle final {
public:
    explicit CacheHandle(HANDLE value = INVALID_HANDLE_VALUE) noexcept : value(value) {}
    ~CacheHandle() { Reset(); }
    CacheHandle(const CacheHandle&) = delete;
    CacheHandle& operator=(const CacheHandle&) = delete;
    bool Valid() const noexcept { return value != nullptr && value != INVALID_HANDLE_VALUE; }
    void Reset() noexcept {
        if (Valid()) CloseHandle(value);
        value = INVALID_HANDLE_VALUE;
    }
    HANDLE value;
};

bool MissingCachePath(DWORD error) noexcept {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

std::filesystem::path CacheNativePath(const std::filesystem::path& path) {
    auto native = std::filesystem::absolute(path).lexically_normal().native();
    if (native.starts_with(L"\\\\?\\")) return native;
    if (native.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + native.substr(2);
    return L"\\\\?\\" + native;
}

void CacheIoLog(const std::shared_ptr<StructuredLogger>& logger, LogLevel level,
    std::string_view event, const std::filesystem::path& path, std::string_view api,
    DWORD error = ERROR_SUCCESS, ULONGLONG elapsed = 0) {
    if (!logger) return;
    LogDetails details;
    details.event_id = event;
    details.thread_domain = LogThreadDomain::Worker;
    const auto utf8 = path.u8string();
    static_cast<void>(logger->Log(level, "plugin-cache",
        "api=" + std::string(api) + " cache=" +
            std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size()) +
            " error=" + std::to_string(error) + " elapsed_ms=" + std::to_string(elapsed),
        std::move(details)));
}

bool RemoveCacheEntry(const std::filesystem::path& path, DWORD attributes,
    std::error_code& error, const std::shared_ptr<StructuredLogger>& logger) {
    const bool directory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool readonly = !directory && (attributes & FILE_ATTRIBUTE_READONLY) != 0;
    constexpr auto api = "CreateFileW.DELETE/FileDispositionInfo";
    CacheIoLog(logger, LogLevel::Info, "plugin.cache.remove.begin", path, api);
    const auto began = GetTickCount64();
    DWORD failure = ERROR_SUCCESS;
    if (readonly && !SetFileAttributesW(path.c_str(), attributes & ~FILE_ATTRIBUTE_READONLY)) {
        failure = GetLastError();
    } else {
        // DeleteFileW can itself select POSIX semantics on current Windows.
        // Use the same legacy disposition contract as ReliableStorage::Delete,
        // without requesting FILE_WRITE_ATTRIBUTES for ordinary cache files.
        CacheHandle target(CreateFileW(path.c_str(), DELETE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        if (!target.Valid()) {
            failure = GetLastError();
        } else {
            CacheIoLog(logger, LogLevel::Info, "plugin.cache.remove.opened", path,
                "CreateFileW.DELETE", ERROR_SUCCESS, GetTickCount64() - began);
            FILE_DISPOSITION_INFO disposition{TRUE};
            if (!SetFileInformationByHandle(target.value, FileDispositionInfo,
                    &disposition, sizeof(disposition))) failure = GetLastError();
            CacheIoLog(logger, failure ? LogLevel::Warning : LogLevel::Info,
                "plugin.cache.remove.marked", path, "FileDispositionInfo", failure,
                GetTickCount64() - began);
            target.Reset();
        }
        if (failure && readonly && !MissingCachePath(failure)) {
            static_cast<void>(SetFileAttributesW(path.c_str(), attributes));
        }
    }
    if (MissingCachePath(failure)) failure = ERROR_SUCCESS;
    CacheIoLog(logger, failure ? LogLevel::Warning : LogLevel::Info,
        "plugin.cache.remove.end", path, api, failure, GetTickCount64() - began);
    error = std::error_code(static_cast<int>(failure), std::system_category());
    return failure == ERROR_SUCCESS;
}

bool RemoveCacheTree(const std::filesystem::path& path, std::error_code& error,
    std::stop_token stop, const std::shared_ptr<StructuredLogger>& logger);

bool RemoveCacheContents(const std::filesystem::path& path, bool preserve_owner,
    std::error_code& error, std::stop_token stop,
    const std::shared_ptr<StructuredLogger>& logger) {
    for (std::filesystem::directory_iterator it(path, error), end;
         !error && it != end; it.increment(error)) {
        if (stop.stop_requested()) { error = std::make_error_code(std::errc::operation_canceled); return false; }
        if (preserve_owner && it->path().filename() == kCacheOwnerFile) continue;
        if (!RemoveCacheTree(it->path(), error, stop, logger)) return false;
    }
    return !error;
}

bool RemoveCacheTree(const std::filesystem::path& path, std::error_code& error,
    std::stop_token stop, const std::shared_ptr<StructuredLogger>& logger) {
    if (stop.stop_requested()) { error = std::make_error_code(std::errc::operation_canceled); return false; }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD failure = GetLastError();
        error = MissingCachePath(failure) ? std::error_code{} :
            std::error_code(static_cast<int>(failure), std::system_category());
        return !error;
    }
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
        !RemoveCacheContents(path, false, error, stop, logger)) return false;
    if (stop.stop_requested()) { error = std::make_error_code(std::errc::operation_canceled); return false; }
    return RemoveCacheEntry(path, attributes, error, logger);
}

std::optional<DWORD> CacheProcessId(std::wstring_view name) noexcept {
    const auto dash = name.find(L'-');
    const auto digits = name.substr(0, dash);
    if (digits.empty()) return std::nullopt;
    std::uint64_t pid{};
    for (auto ch : digits) {
        if (ch < L'0' || ch > L'9' || pid > (MAXDWORD - (ch - L'0')) / 10) return std::nullopt;
        pid = pid * 10 + ch - L'0';
    }
    if (!pid) return std::nullopt;
    if (dash != std::wstring_view::npos) {
        const auto guid = name.substr(dash + 1);
        if (!guid.empty() && guid.front() >= L'1' && guid.front() <= L'9' &&
            std::all_of(guid.begin(), guid.end(), [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; }))
            return static_cast<DWORD>(pid);
        if (guid.size() != 38 || guid.front() != L'{' || guid.back() != L'}') return std::nullopt;
        for (std::size_t i = 1; i < 37; ++i) {
            if (i == 9 || i == 14 || i == 19 || i == 24) {
                if (guid[i] != L'-') return std::nullopt;
            } else if (!((guid[i] >= L'0' && guid[i] <= L'9') ||
                         (guid[i] >= L'a' && guid[i] <= L'f') ||
                         (guid[i] >= L'A' && guid[i] <= L'F'))) return std::nullopt;
        }
    }
    return static_cast<DWORD>(pid);
}

bool CacheProcessAlive(DWORD pid) noexcept {
    CacheHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process.Valid()) return GetLastError() != ERROR_INVALID_PARAMETER;
    DWORD status{};
    return !GetExitCodeProcess(process.value, &status) || status == STILL_ACTIVE;
}

bool CopyPackageTree(
    const std::filesystem::path& source,
    const std::filesystem::path& destination,
    std::string& failure) {
    std::error_code error;
    std::filesystem::create_directories(destination, error);
    if (error) {
        failure = "shadow staging directory could not be created";
        return false;
    }
    // Keep a bounded list per in-flight package. Overlap two copies for
    // asset-heavy packages, joining both before validation or cleanup.
    constexpr std::size_t kBatchSize = 64;
    std::vector<std::filesystem::path> files;
    const auto copy = [&](std::size_t first, std::size_t last) {
        std::error_code result;
        for (auto i = first; i < last && !result; ++i) {
            std::filesystem::copy_file(source / files[i], destination / files[i],
                std::filesystem::copy_options::overwrite_existing, result);
        }
        return result;
    };
    const auto flush = [&] {
        if (files.size() < 16) {
            error = copy(0, files.size());
        } else {
            const auto middle = files.size() / 2;
            auto later = std::async(std::launch::async | std::launch::deferred, copy, middle, files.size());
            error = copy(0, middle);
            const auto second = later.get();
            if (!error) error = second;
        }
        files.clear();
    };
    for (std::filesystem::recursive_directory_iterator iterator(source, error), end;
         !error && iterator != end; iterator.increment(error)) {
        const auto status = iterator->symlink_status(error);
        if (error) break;
        if (std::filesystem::is_symlink(status)) {
            failure = "package tree contains a reparse point";
            return false;
        }
        const std::filesystem::path relative = iterator->path().lexically_relative(source);
        if (std::filesystem::is_directory(status)) {
            std::filesystem::create_directory(destination / relative, error);
        } else if (std::filesystem::is_regular_file(status)) {
            files.push_back(relative);
            if (files.size() == kBatchSize) flush();
        } else {
            failure = "package tree contains a non-regular entry";
            return false;
        }
        if (error) break;
    }
    if (!error && !files.empty()) flush();
    if (error) {
        failure = "package tree copy failed: " + error.message();
        return false;
    }
    return true;
}

}  // namespace

std::filesystem::path CreatePluginCacheDirectory(const std::filesystem::path& plugin_directory) {
    const auto root = plugin_directory / L".cache";
    std::filesystem::create_directories(root);
    const auto pid = std::to_wstring(GetCurrentProcessId());
    for (std::uint64_t suffix = 0;; ++suffix) {
        const auto path = root / (suffix == 0 ? pid : pid + L"-" + std::to_wstring(suffix));
        std::error_code error;
        if (std::filesystem::create_directory(path, error)) return path;
        if (error) throw std::filesystem::filesystem_error(
            "plugin cache directory could not be created", path, error);
    }
}

bool RemovePluginCacheTree(const std::filesystem::path& path, std::error_code& error,
    std::stop_token stop, const std::shared_ptr<StructuredLogger>& logger) noexcept {
    try {
        error.clear();
        return RemoveCacheTree(CacheNativePath(path), error, stop, logger);
    } catch (const std::filesystem::filesystem_error& failure) {
        error = failure.code();
    } catch (const std::bad_alloc&) {
        error = std::make_error_code(std::errc::not_enough_memory);
    } catch (...) {
        error = std::make_error_code(std::errc::io_error);
    }
    return false;
}

PluginCacheReclaimResult ReclaimStalePluginCaches(const std::filesystem::path& cache_root,
    std::stop_token stop, const std::shared_ptr<StructuredLogger>& logger) noexcept {
    PluginCacheReclaimResult result;
    try {
        HANDLE worker{};
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                &worker, THREAD_TERMINATE, FALSE, 0)) { ++result.failed; return result; }
        CacheHandle thread(worker);
        std::stop_callback cancel_io(stop, [worker] { CancelSynchronousIo(worker); });
        if (stop.stop_requested()) return result;
        const auto native = CacheNativePath(cache_root);
        CacheHandle root(CreateFileW(native.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!root.Valid()) {
            if (!MissingCachePath(GetLastError())) ++result.failed;
            return result;
        }
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        if (!GetFileInformationByHandleEx(root.value, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
            !(attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) { ++result.failed; return result; }
        std::error_code error;
        for (std::filesystem::directory_iterator it(native, error), end;
             !error && it != end && !stop.stop_requested(); it.increment(error)) {
            const auto path = it->path();
            const auto pid = CacheProcessId(path.filename().native());
            if (!pid) continue;
            CacheHandle claim(CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            if (!claim.Valid()) {
                const auto failure = GetLastError();
                if (failure == ERROR_SHARING_VIOLATION || failure == ERROR_LOCK_VIOLATION) ++result.in_use;
                else if (!MissingCachePath(failure) && !stop.stop_requested()) ++result.failed;
                continue;
            }
            if (!GetFileInformationByHandleEx(claim.value, FileAttributeTagInfo, &attributes, sizeof(attributes))) {
                ++result.failed; continue;
            }
            if (!(attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            const auto owner_path = path / kCacheOwnerFile;
            CacheHandle owner(CreateFileW(owner_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            if (!owner.Valid()) {
                const DWORD failure = GetLastError();
                if (failure == ERROR_SHARING_VIOLATION || failure == ERROR_LOCK_VIOLATION ||
                    (MissingCachePath(failure) && CacheProcessAlive(*pid))) {
                    ++result.in_use; continue;
                }
                if (!MissingCachePath(failure)) {
                    if (!stop.stop_requested()) ++result.failed;
                    continue;
                }
            } else if (!GetFileInformationByHandleEx(owner.value, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
                       (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            const auto began = GetTickCount64();
            CacheIoLog(logger, LogLevel::Info, "plugin.cache.reclaim.begin", path, "Win32");
            if (!RemoveCacheContents(path, true, error, stop, logger)) {
                if (stop.stop_requested()) break;
                ++result.failed;
                CacheIoLog(logger, LogLevel::Warning, "plugin.cache.reclaim.failed", path,
                    "Win32", static_cast<DWORD>(error.value()), GetTickCount64() - began);
                error.clear(); continue;
            }
            if (stop.stop_requested()) break;
            owner.Reset();
            if (!RemovePluginCacheTree(owner_path, error, stop, logger)) {
                if (stop.stop_requested()) break;
                ++result.failed; error.clear(); continue;
            }
            FILE_DISPOSITION_INFO disposition{TRUE};
            const BOOL deleted = SetFileInformationByHandle(claim.value, FileDispositionInfo,
                &disposition, sizeof(disposition));
            const DWORD failure = deleted ? ERROR_SUCCESS : GetLastError();
            claim.Reset();
            if (deleted) ++result.reclaimed;
            else ++result.failed;
            CacheIoLog(logger, deleted ? LogLevel::Info : LogLevel::Warning,
                deleted ? "plugin.cache.reclaim.end" : "plugin.cache.reclaim.failed",
                path, "FileDispositionInfo", failure, GetTickCount64() - began);
        }
        if (error && !stop.stop_requested()) ++result.failed;
    } catch (...) {
        if (!stop.stop_requested()) ++result.failed;
    }
    return result;
}

PluginShadowStore::PluginShadowStore(std::filesystem::path root, PluginShadowStoreOptions options)
    : root_(std::move(root)), options_(options) {}

void PluginShadowStore::RemoveTree(const std::filesystem::path& path, std::error_code& error) const noexcept {
    if (options_.atomic_publish) std::filesystem::remove_all(path, error);
    else RemovePluginCacheTree(path, error);
}

PluginShadowResult PluginShadowStore::Stage(const PluginCatalogEntry& entry) try {
    if (!entry.LoadCandidate() || !entry.manifest) return {{}, "catalog entry is not loadable"};
    const std::filesystem::path plugin_root = root_ / entry.manifest->id;
    std::error_code error;
    std::uint64_t generation{};
    std::filesystem::path destination;
    do {
        generation = next_generation_.fetch_add(1, std::memory_order_relaxed);
        destination = plugin_root / std::to_wstring(generation);
        error.clear();
    } while (std::filesystem::exists(destination, error) && !error);
    if (error) return {{}, "shadow generation availability check failed"};
    const auto staging = options_.atomic_publish
        ? plugin_root / (L".staging-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(generation))
        : destination;
    if (options_.atomic_publish) {
        RemoveTree(staging, error);
        if (error) return {{}, "shadow staging directory cleanup failed: " + error.message()};
    }
    // From here the new tree belongs to this attempt until its complete
    // generation record has been constructed, even if a copy throws.
    struct PendingGeneration {
        const PluginShadowStore& store;
        const std::filesystem::path* path;
        ~PendingGeneration() {
            if (path) {
                std::error_code ignored;
                store.RemoveTree(*path, ignored);
            }
        }
    } pending{*this, &staging};
    std::string failure;
    if (!CopyPackageTree(entry.package_root, staging, failure)) return {{}, std::move(failure)};
    auto bytes = detail::ReadPluginManifestFile(staging / L"manifest.json");
    if (!bytes || *bytes != entry.manifest_bytes) {
        return {{}, "package manifest changed or became unavailable during staging"};
    }
    if (options_.atomic_publish) {
        const auto confined = OpenConfinedPluginPackageFile(staging, entry.manifest->entry, true);
        if (!confined.Ok()) return {{}, "shadow entry validation failed: " + confined.message};
        for (unsigned attempt = 0; attempt != 10; ++attempt) {
            error.clear();
            std::filesystem::rename(staging, destination, error);
            if (!error) break;
            Sleep(10u * (attempt + 1u));
        }
        if (error) return {{}, "shadow generation publish failed: " + error.message()};
        pending.path = &destination;
    }
    auto published = OpenConfinedPluginPackageFile(destination, entry.manifest->entry, true);
    if (!published.Ok()) return {{}, "published shadow entry validation failed: " + published.message};
    PluginShadowResult result{PluginShadowGeneration{entry.manifest->id, generation, destination,
        std::move(published.path), *entry.manifest, std::move(*bytes)}, {}};
    pending.path = nullptr;
    return result;
} catch (const std::bad_alloc&) {
    return {{}, "out of memory"};
}

void PluginShadowStore::Retire(const PluginShadowGeneration& generation) noexcept {
    std::error_code error;
    RemoveTree(generation.package_root, error);
}

void PluginShadowStore::CleanupPluginExcept(
    std::string_view plugin_id, std::optional<std::uint64_t> keep_generation) noexcept {
    const std::filesystem::path plugin_root = root_ / std::string(plugin_id);
    std::error_code error;
    for (std::filesystem::directory_iterator iterator(plugin_root, error), end;
         !error && iterator != end; iterator.increment(error)) {
        if (keep_generation && iterator->path().filename() == std::to_wstring(*keep_generation)) {
            continue;
        }
        RemoveTree(iterator->path(), error);
        error.clear();
    }
}

void PluginShadowStore::Cleanup() noexcept {
    std::error_code error;
    RemoveTree(root_, error);
}

ABC_NAMESPACE_END
