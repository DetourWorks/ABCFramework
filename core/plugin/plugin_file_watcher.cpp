#include <abc/brand_config.hpp>
#include "abc/plugin_file_watcher.hpp"

#include "plugin_directory_entries.hpp"
#include "plugin_publication.hpp"

#include <algorithm>
#include <thread>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace {

std::string Utf8(const std::filesystem::path& path) {
    const std::u8string value = path.generic_u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

template<class Visitor>
DWORD VisitPackage(const std::filesystem::path& package, Visitor visit) {
    std::vector<std::filesystem::path> pending(1);
    while (!pending.empty()) {
        auto relative = std::move(pending.back());
        pending.pop_back();
        const auto directory = relative.empty() ? package : package / relative;
        bool more = true;
        const DWORD error = detail::VisitPluginDirectory(directory,
            [&](std::wstring_view name, const FILE_ID_BOTH_DIR_INFO& file) {
                auto path = relative / name;
                if ((file.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ==
                    FILE_ATTRIBUTE_DIRECTORY) {
                    pending.push_back(std::move(path));
                    return true;
                }
                more = visit(path, file);
                return more;
            });
        if (!more || error != ERROR_SUCCESS) return error;
    }
    return ERROR_SUCCESS;
}

std::string PackageSignature(const std::filesystem::path& package) {
    std::vector<std::string> records;
    // Publishers can preserve size and last-write time. Read the file ID and
    // change time in directory batches, without opening every payload file.
    const DWORD error = VisitPackage(package,
        [&](const std::filesystem::path& path, const FILE_ID_BOTH_DIR_INFO& file) {
            if (file.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                records.push_back(Utf8(path) + ":reparse");
            } else {
                records.push_back(Utf8(path) + ':' + std::to_string(file.EndOfFile.QuadPart) +
                    ':' + std::to_string(file.LastWriteTime.QuadPart) +
                    ':' + std::to_string(file.ChangeTime.QuadPart) +
                    ':' + std::to_string(file.FileId.QuadPart));
            }
            return true;
        });
    if (error != ERROR_SUCCESS) return "error:" + std::to_string(error);
    std::sort(records.begin(), records.end());
    std::string result;
    for (const std::string& record : records) {
        result.append(record);
        result.push_back('\n');
    }
    return result;
}

}  // namespace

bool detail::PluginPublicationBusy(const std::filesystem::path& package) {
    // Only check packages about to be consumed, never every file on every
    // scan. Permanent errors still go through normal catalog diagnostics.
    bool busy = false;
    const DWORD error = VisitPackage(package,
        [&](const std::filesystem::path& path, const FILE_ID_BOTH_DIR_INFO& file) {
            if (file.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return true;
            // A publisher may allow reads between chunks. Probe for an open
            // writer as well, without blocking ordinary readers or replacement.
            const HANDLE handle = CreateFileW((package / path).c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
            else busy = GetLastError() == ERROR_SHARING_VIOLATION;
            return !busy;
        });
    return busy || error == ERROR_SHARING_VIOLATION;
}

PluginFileWatcher::PluginFileWatcher(
    std::filesystem::path plugin_root, PluginFileWatcherOptions options)
    : plugin_root_(std::move(plugin_root)), options_(options) {}

PluginFileWatcher::~PluginFileWatcher() { Stop(); }

bool PluginFileWatcher::Start(Callback callback) {
    return callback && StartWorker(std::move(callback));
}

bool PluginFileWatcher::StartQueued() {
    return StartWorker({});
}

bool PluginFileWatcher::HasChanges() const noexcept {
    return has_changes_.load(std::memory_order_acquire);
}

std::vector<std::string> PluginFileWatcher::TakeChanges() {
    if (!HasChanges()) return {};
    std::scoped_lock lock(mutex_);
    has_changes_.store(false, std::memory_order_release);
    return std::exchange(queued_, {});
}

bool PluginFileWatcher::StartWorker(Callback callback) {
    std::scoped_lock lock(mutex_);
    if (worker_.joinable()) return false;
    const HANDLE change = FindFirstChangeNotificationW(
        plugin_root_.c_str(), TRUE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
            FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE |
            FILE_NOTIFY_CHANGE_CREATION);
    if (change == INVALID_HANDLE_VALUE) return false;
    detail::DirectoryWatch watch(change);
    if (!watch.stop) return false;
    try {
        observations_.clear();
        initialized_ = false;
        static_cast<void>(PollLocked(Clock::now()));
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

void PluginFileWatcher::Stop() noexcept {
    Callback retired;
    std::jthread worker;
    {
        std::scoped_lock lock(mutex_);
        if (!worker_.joinable()) return;
        worker_.request_stop();
        worker = std::move(worker_);
        // A new watch can start while the previous callback finishes.
        retired.swap(callback_);
        queued_.clear();
        has_changes_.store(false, std::memory_order_release);
    }
    worker.join();
}

bool PluginFileWatcher::Running() const noexcept {
    std::scoped_lock lock(mutex_);
    return worker_.joinable();
}

void PluginFileWatcher::SetDiagnosticsEnabled(const bool enabled) noexcept {
    if (diagnostics_enabled_.exchange(enabled, std::memory_order_acq_rel) == enabled ||
        !enabled) {
        return;
    }
    notifications_.store(0, std::memory_order_relaxed);
    scans_.store(0, std::memory_order_relaxed);
    changed_packages_.store(0, std::memory_order_relaxed);
    total_scan_nanoseconds_.store(0, std::memory_order_relaxed);
    maximum_scan_nanoseconds_.store(0, std::memory_order_relaxed);
}

PluginFileWatcherDiagnostics PluginFileWatcher::Diagnostics() const noexcept {
    return {
        notifications_.load(std::memory_order_relaxed),
        scans_.load(std::memory_order_relaxed),
        changed_packages_.load(std::memory_order_relaxed),
        total_scan_nanoseconds_.load(std::memory_order_relaxed),
        maximum_scan_nanoseconds_.load(std::memory_order_relaxed)};
}

void PluginFileWatcher::ResetBaseline() noexcept {
    std::scoped_lock lock(mutex_);
    queued_.clear();
    has_changes_.store(false, std::memory_order_release);
    // Snapshot the caller's publication now. The next notification may
    // already describe a different package revision.
    observations_.clear();
    initialized_ = false;
    try {
        static_cast<void>(PollLocked(Clock::now()));
    } catch (...) {
        observations_.clear();
        initialized_ = false;
    }
}

void PluginFileWatcher::ResetPackageBaseline(const std::filesystem::path& package) {
    std::scoped_lock lock(mutex_);
    if (!initialized_) return;
    const auto name = Utf8(package.filename());
    std::erase(queued_, name);
    has_changes_.store(!queued_.empty(), std::memory_order_release);
    std::error_code error;
    if (std::filesystem::is_directory(package, error)) {
        observations_.insert_or_assign(name, Observation{PackageSignature(package), Clock::now(), false});
    } else if (!error || error == std::errc::no_such_file_or_directory) {
        observations_.erase(name);
    }
}

std::unordered_map<std::string, std::string> PluginFileWatcher::Scan() const {
    const bool measure = diagnostics_enabled_.load(std::memory_order_relaxed);
    const auto started = measure ? Clock::now() : Clock::time_point{};
    std::unordered_map<std::string, std::string> result;
    std::error_code error;
    for (std::filesystem::directory_iterator iterator(plugin_root_, error), end;
         !error && iterator != end; iterator.increment(error)) {
        if (iterator->path().filename() == L".cache") continue;
        if (!iterator->is_directory(error) || iterator->is_symlink(error)) {
            error.clear();
            continue;
        }
        result.emplace(Utf8(iterator->path().filename()), PackageSignature(iterator->path()));
    }
    if (measure) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now() - started).count();
        const auto value = static_cast<std::uint64_t>((std::max)(elapsed, std::int64_t{}));
        total_scan_nanoseconds_.fetch_add(value, std::memory_order_relaxed);
        std::uint64_t maximum = maximum_scan_nanoseconds_.load(std::memory_order_relaxed);
        while (maximum < value && !maximum_scan_nanoseconds_.compare_exchange_weak(
                   maximum, value, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
        scans_.fetch_add(1, std::memory_order_release);
    }
    return result;
}

std::vector<std::string> PluginFileWatcher::PollLocked(Clock::time_point now) {
    const auto current = Scan();
    if (!initialized_) {
        initialized_ = true;
        for (const auto& [id, signature] : current) {
            observations_.emplace(id, Observation{signature, now, false});
        }
        return {};
    }
    for (const auto& [id, signature] : current) {
        auto [position, inserted] = observations_.try_emplace(
            id, Observation{signature, now, true});
        if (!inserted && position->second.signature != signature) {
            position->second.signature = signature;
            position->second.changed_at = now;
            position->second.pending = true;
        }
    }
    for (auto& [id, observation] : observations_) {
        if (!current.contains(id) && observation.signature != "<removed>") {
            observation.signature = "<removed>";
            observation.changed_at = now;
            observation.pending = true;
        }
    }
    std::vector<std::string> changed;
    for (auto iterator = observations_.begin(); iterator != observations_.end();) {
        Observation& observation = iterator->second;
        if (observation.pending && now - observation.changed_at >= options_.debounce) {
            if (observation.signature != "<removed>" &&
                detail::PluginPublicationBusy(plugin_root_ / std::u8string(iterator->first.begin(), iterator->first.end()))) {
                // No filesystem event is guaranteed on unlock. Reuse the
                // settling timer for this package without delaying its peers.
                const auto retry = (std::max)({options_.poll_interval, options_.debounce,
                    std::chrono::milliseconds(1)});
                observation.changed_at = now + retry - options_.debounce;
                ++iterator;
                continue;
            }
            observation.pending = false;
            changed.push_back(iterator->first);
            if (observation.signature == "<removed>") {
                iterator = observations_.erase(iterator);
                continue;
            }
        }
        ++iterator;
    }
    std::sort(changed.begin(), changed.end());
    if (diagnostics_enabled_.load(std::memory_order_relaxed)) {
        changed_packages_.fetch_add(changed.size(), std::memory_order_relaxed);
    }
    return changed;
}

std::vector<std::string> PluginFileWatcher::PollForTests(Clock::time_point now) {
    std::scoped_lock lock(mutex_);
    return PollLocked(now);
}

void PluginFileWatcher::Run(std::stop_token stop_token, void* watch_state) {
    const auto& watch = *static_cast<const detail::DirectoryWatch*>(watch_state);
    const HANDLE change = watch.change.get();
    const HANDLE stop_event = watch.stop.get();
    std::stop_callback stop_callback(stop_token, [stop_event] {
        static_cast<void>(SetEvent(stop_event));
    });
    const HANDLE events[]{stop_event, change};
    const auto wait_timeout = [](const Clock::duration remaining) {
        if (remaining <= Clock::duration::zero()) return DWORD{};
        const auto rounded = std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
        return static_cast<DWORD>((std::min)(
            rounded, static_cast<std::int64_t>(INFINITE - 1)));
    };

    // Coalesce scans within a burst without postponing the next publication
    // past its debounce window when the configured poll interval is longer.
    const auto interval = (std::max)(std::chrono::milliseconds::zero(),
        (std::min)(options_.poll_interval, options_.debounce));
    auto next_scan = Clock::time_point::min();
    auto deadline = Clock::time_point::max();
    for (;;) {
        const DWORD timeout = deadline == Clock::time_point::max()
            ? INFINITE : wait_timeout(deadline - Clock::now());
        const DWORD signaled = WaitForMultipleObjects(2, events, FALSE, timeout);
        if (signaled == WAIT_OBJECT_0 + 1) {
            if (diagnostics_enabled_.load(std::memory_order_relaxed)) {
                notifications_.fetch_add(1, std::memory_order_relaxed);
            }
            // Rearm before walking the packages. Writes during the scan must
            // cause another observation, even when they are in the same file.
            if (FindNextChangeNotification(change) == FALSE) break;
            if (Clock::now() < next_scan) {
                deadline = (std::min)(deadline, next_scan);
                continue;
            }
        } else if (signaled != WAIT_TIMEOUT) {
            break;
        }

        std::vector<std::string> changed;
        Callback callback;
        {
            std::scoped_lock lock(mutex_);
            if (stop_token.stop_requested()) break;
            const auto now = Clock::now();
            changed = PollLocked(now);
            next_scan = changed.empty() ? now + interval : Clock::time_point::min();
            // The settling scan itself may observe a newer signature. Keep
            // the timer armed until every pending package has settled.
            deadline = Clock::time_point::max();
            for (const auto& [id, observation] : observations_) {
                if (observation.pending) {
                    deadline = (std::min)(deadline, observation.changed_at + options_.debounce);
                }
            }
            callback = callback_;
            if (!callback && !changed.empty()) {
                for (auto& name : changed) {
                    if (std::ranges::find(queued_, name) == queued_.end()) queued_.push_back(std::move(name));
                }
                has_changes_.store(true, std::memory_order_release);
            }
        }
        if (!changed.empty() && callback) callback(std::move(changed));
    }
}

ABC_NAMESPACE_END
