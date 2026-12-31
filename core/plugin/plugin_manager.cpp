#include <abc/plugin_manager.hpp>
#include "plugin_publication.hpp"
#include <abc/plugin_module_loader.hpp>
#include <abc/ui_service_abi.hpp>
#include <abc/runtime_session.hpp>

#include <abc/file_move.hpp>
#include <abc/json.hpp>
#include "abc/hook_manager.hpp"
#include "abc/i18n.hpp"
#include "abc/plugin_capability_policy.hpp"
#include "abc/plugin_dependency_resolver.hpp"
#include "abc/plugin_native_dependency.hpp"
#include "abc/plugin_package.hpp"
#include "abc/plugin_profile.hpp"
#include "abc/scoped_platform_services.hpp"
#include "abc/web_server.hpp"
#include "abc/structured_logger.hpp"
#include "abc/thread_local_value.hpp"
#include "abc/plugin_image_quiesce.hpp"

#include <Windows.h>
#include <Psapi.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <numeric>
#include <fstream>
#include <future>
#include <iomanip>
#include <limits>
#include <malloc.h>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

ABC_NAMESPACE_BEGIN

struct PluginCacheOwnerLease final {
    PluginCacheOwnerLease() = default;
    ~PluginCacheOwnerLease() {
        std::error_code error;
        if (value != INVALID_HANDLE_VALUE) {
            CloseHandle(value);
            RemovePluginCacheTree(directory, error);
        } else if (!directory.empty()) {
            // Never recurse into an unclaimed directory on acquisition failure.
            std::filesystem::remove(directory, error);
        }
    }

    std::filesystem::path directory;
    PluginCacheOwnerLease(const PluginCacheOwnerLease&) = delete;
    PluginCacheOwnerLease& operator=(const PluginCacheOwnerLease&) = delete;

    HANDLE value{INVALID_HANDLE_VALUE};
};

namespace {

PluginManager* g_manager{};
bool g_process_quarantined{};
std::atomic<std::uint64_t> g_game_update_calls{};
std::atomic<std::uint64_t> g_game_update_ticks{};
std::atomic<std::uint64_t> g_draw_calls{};
abc::ThreadLocalObject<std::string> g_loading_plugin_id;
abc::ThreadLocalObject<std::filesystem::path> g_loading_package_directory;
abc::ThreadLocalScalar<abc::LogThreadDomain> g_log_thread_domain;
struct CallbackFrame {
    std::shared_ptr<abc::PluginScope> scope;
    std::uint64_t generation;
    bool lifecycle;
};
abc::ThreadLocalScalar<const CallbackFrame*> g_callback_frame;
abc::ThreadLocalScalar<std::unique_lock<std::mutex>*> g_lifecycle_plugin_lock;

constexpr std::chrono::milliseconds kEnablementStopTimeout{5000};
constexpr auto kPublicationRetryMs = PluginFileWatcherOptions{}.debounce.count();
constexpr std::wstring_view kPluginCacheOwnerFile{L".owner.lock"};

abc::PluginEnablementStore EnablementFor(const std::filesystem::path& root) {
    return abc::PluginEnablementStore(root / L"config" / L"plugin-enablement.json");
}

// The editor can open the published name after the watcher signals but
// before maintenance reads it. Hold a shared read lease for the load, allowing
// atomic replacement. A sharing violation needs another read even if closing
// the handle never signals a directory change. Parse errors wait for an edit.
bool LoadPublishedEnablement(const std::filesystem::path& root, abc::PluginEnablementStore& store,
    std::atomic_bool& pending, std::atomic<std::uint64_t>& deadline, std::string& error) {
    const auto file = root / L"config" / L"plugin-enablement.json";
    const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_SHARING_VIOLATION) {
            // Retry at the publication cadence, even when closing the writer
            // produces no new notification. Preserve an earlier package retry.
            const auto now = GetTickCount64();
            const auto retry = now + PluginConfigWatcherOptions{}.debounce.count();
            auto due = deadline.load(std::memory_order_acquire);
            pending.store(true, std::memory_order_release);
            if (due <= now || due > retry) {
                deadline.compare_exchange_strong(due, retry, std::memory_order_release);
            }
            return false;
        }
        // Load handles missing documents and reports permanent failures.
        return store.Load(&error);
    }
    const std::unique_ptr<void, decltype(&CloseHandle)> lease(handle, CloseHandle);
    return store.Load(&error);
}

bool QuiescePluginModule(const std::unique_ptr<IPluginModule>& module,
    std::chrono::steady_clock::time_point deadline) noexcept {
    return !module || module->QuiesceThreads(deadline);
}

std::unique_ptr<abc::ScopedPlatformServices> CreatePlatformServices(
    abc::CoreMemoryServices memory_services,
    std::shared_ptr<abc::ResourceLedger> ledger,
    std::unique_ptr<abc::HookBackend> hook_backend,
    std::shared_ptr<abc::HookManager> hooks) {
    if (hooks) return std::make_unique<abc::ScopedPlatformServices>(
        std::move(memory_services), std::move(ledger), std::move(hooks));
    if (hook_backend != nullptr) {
        return std::make_unique<abc::ScopedPlatformServices>(
            std::move(memory_services), std::move(ledger), std::move(hook_backend));
    }
    return std::make_unique<abc::ScopedPlatformServices>(
        std::move(memory_services), std::move(ledger));
}

std::unique_ptr<PluginCacheOwnerLease> AcquirePluginCacheOwner(
    const std::filesystem::path& plugin_directory) {
    auto lease = std::make_unique<PluginCacheOwnerLease>();
    lease->directory = CreatePluginCacheDirectory(plugin_directory);
    const auto owner_file = lease->directory / kPluginCacheOwnerFile;
    lease->value = CreateFileW(owner_file.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
        nullptr, CREATE_NEW, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (lease->value == INVALID_HANDLE_VALUE) {
        const std::error_code error(static_cast<int>(GetLastError()), std::system_category());
        throw std::filesystem::filesystem_error(
            "plugin cache ownership could not be acquired", owner_file, error);
    }
    return lease;
}

class ScopedLogThreadDomain final {
public:
    explicit ScopedLogThreadDomain(abc::LogThreadDomain domain) noexcept
        : previous_(g_log_thread_domain.Get()) {
        g_log_thread_domain.Set(domain);
    }

    ~ScopedLogThreadDomain() { g_log_thread_domain.Set(previous_); }

private:
    abc::LogThreadDomain previous_;
};

class ScopedPluginCallback final {
public:
    ScopedPluginCallback(
        std::shared_ptr<abc::PluginScope> scope,
        std::uint64_t generation,
        bool lifecycle) noexcept
        : frame_{std::move(scope), generation, lifecycle}, previous_(g_callback_frame.Get()) {
        g_callback_frame.Set(&frame_);
    }

    // Update and render already retain the scope in this frame. Pair the same
    // generation barrier with that owner instead of retaining the barrier twice.
    [[nodiscard]] bool EnterFrame() noexcept {
        if (!frame_.scope) return true;
        entered_ = frame_.scope->TryEnterCallbackFast(frame_.generation);
        return entered_;
    }

    ~ScopedPluginCallback() {
        g_callback_frame.Set(previous_);
        if (entered_) frame_.scope->LeaveCallbackFast();
    }

    ScopedPluginCallback(const ScopedPluginCallback&) = delete;
    ScopedPluginCallback& operator=(const ScopedPluginCallback&) = delete;

private:
    // Restore the enclosing callback before releasing this generation's owner.
    const CallbackFrame frame_;
    const CallbackFrame* const previous_;
    bool entered_{};
};

bool MatchesCallback(const abc::PluginScope* scope, std::uint64_t generation, bool lifecycle) noexcept {
    const auto* frame = g_callback_frame.Get();
    return frame && frame->scope.get() == scope && frame->generation == generation &&
        frame->lifecycle == lifecycle;
}

std::chrono::steady_clock::time_point StopDeadlineAfter(
    std::chrono::milliseconds timeout) noexcept {
    const auto bounded = (std::max)(timeout, std::chrono::milliseconds::zero());
    if (bounded == std::chrono::milliseconds::max()) {
        return std::chrono::steady_clock::time_point::max();
    }
    const auto now = std::chrono::steady_clock::now();
    const auto available = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::time_point::max() - now);
    return bounded >= available
        ? std::chrono::steady_clock::time_point::max()
        : now + bounded;
}

std::chrono::milliseconds StopRemaining(
    std::chrono::steady_clock::time_point deadline) noexcept {
    if (deadline == std::chrono::steady_clock::time_point::max()) {
        return std::chrono::milliseconds::max();
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return std::chrono::milliseconds::zero();
    return std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
}

std::wstring WideUtf8(const char* text) {
    if (text == nullptr || *text == '\0') return {};
    const int length = static_cast<int>(std::strlen(text));
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, length, nullptr, 0);
    if (size <= 0) return {};
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, length, result.data(), size);
    return result;
}

std::string Utf8(const std::filesystem::path& path) {
    const auto value = path.wstring();
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        result.data(), size, nullptr, nullptr);
    return result;
}

constexpr std::uintmax_t kMaximumUiWindowStateFileBytes = 2U * 1024U * 1024U;
constexpr std::size_t kMaximumUiPersistentWindows = 10000U;
constexpr std::size_t kMaximumPersistentPluginWindows = 10000U;
constexpr std::size_t kMaximumPersistentPluginFavorites = 10000U;
constexpr std::size_t kMaximumPluginIdBytes = 255U;
constexpr auto kUiWindowStateSaveInterval = std::chrono::milliseconds(500);

struct PersistentUiState final {
    std::vector<abc::UiWindowPersistentState> windows;
    std::unordered_map<std::string, bool> plugin_windows;
    std::unordered_set<std::string> favorites;
};

std::string SerializeUiWindowState(
    const std::vector<abc::UiWindowPersistentState>& windows,
    const std::unordered_map<std::string, bool>& plugin_windows,
    const std::unordered_set<std::string>& favorites) {
    nlohmann::json document{{"schemaVersion", 1}, {"windows", nlohmann::json::array()},
        {"pluginWindows", nlohmann::json::array()}, {"favorites", nlohmann::json::array()}};
    for (const abc::UiWindowPersistentState& window : windows) {
        document["windows"].push_back({
            {"stableId", window.stable_id},
            {"open", window.open},
            {"width", window.width},
            {"height", window.height},
            {"constraints", {
                {"minimumWidth", window.constraints.minimum_width},
                {"minimumHeight", window.constraints.minimum_height},
                {"maximumWidth", window.constraints.maximum_width},
                {"maximumHeight", window.constraints.maximum_height}}}});
    }
    std::vector<std::pair<std::string, bool>> sorted_plugin_windows(
        plugin_windows.begin(), plugin_windows.end());
    std::ranges::sort(sorted_plugin_windows, {}, &std::pair<std::string, bool>::first);
    for (const auto& [plugin_id, visible] : sorted_plugin_windows) {
        document["pluginWindows"].push_back({
            {"pluginId", plugin_id},
            {"visible", visible}});
    }
    std::vector<std::string> sorted_favorites(favorites.begin(), favorites.end());
    std::ranges::sort(sorted_favorites);
    for (const std::string& plugin_id : sorted_favorites) {
        document["favorites"].push_back(plugin_id);
    }
    return document.dump(2) + '\n';
}

PersistentUiState ParseUiWindowState(
    const nlohmann::json& document) {
    if (!document.is_object() || !document.contains("schemaVersion") ||
        !document["schemaVersion"].is_number_integer() || document["schemaVersion"] != 1 ||
        !document.contains("windows") || !document["windows"].is_array() ||
        document["windows"].size() > kMaximumUiPersistentWindows) {
        throw std::runtime_error("UI window state document is invalid");
    }

    PersistentUiState result;
    result.windows.reserve(document["windows"].size());
    for (const nlohmann::json& item : document["windows"]) {
        if (!item.is_object() || !item.contains("constraints") ||
            !item["constraints"].is_object()) {
            throw std::runtime_error("UI window state record is invalid");
        }
        const nlohmann::json& constraints = item["constraints"];
        abc::UiWindowPersistentState state;
        state.stable_id = item.at("stableId").get<std::string>();
        state.open = item.at("open").get<bool>();
        state.width = item.at("width").get<float>();
        state.height = item.at("height").get<float>();
        state.constraints = {
            constraints.at("minimumWidth").get<float>(),
            constraints.at("minimumHeight").get<float>(),
            constraints.at("maximumWidth").get<float>(),
            constraints.at("maximumHeight").get<float>()};
        result.windows.push_back(std::move(state));
    }

    if (document.contains("favorites")) {
        const nlohmann::json& favorites = document["favorites"];
        if (!favorites.is_array() || favorites.size() > kMaximumPersistentPluginFavorites) {
            throw std::runtime_error("plugin favorites collection is invalid");
        }
        result.favorites.reserve(favorites.size());
        for (const nlohmann::json& item : favorites) {
            if (!item.is_string()) throw std::runtime_error("plugin favorite record is invalid");
            std::string plugin_id = item.get<std::string>();
            if (plugin_id.empty() || plugin_id.size() > kMaximumPluginIdBytes ||
                !result.favorites.insert(std::move(plugin_id)).second) {
                throw std::runtime_error("plugin favorite value is invalid");
            }
        }
    }
    if (!document.contains("pluginWindows")) return result;
    const nlohmann::json& plugin_windows = document["pluginWindows"];
    if (!plugin_windows.is_array() ||
        plugin_windows.size() > kMaximumPersistentPluginWindows) {
        throw std::runtime_error("plugin window state collection is invalid");
    }
    result.plugin_windows.reserve(plugin_windows.size());
    for (const nlohmann::json& item : plugin_windows) {
        if (!item.is_object()) {
            throw std::runtime_error("plugin window state record is invalid");
        }
        std::string plugin_id = item.at("pluginId").get<std::string>();
        const bool visible = item.at("visible").get<bool>();
        if (plugin_id.empty() || plugin_id.size() > kMaximumPluginIdBytes ||
            !result.plugin_windows.emplace(std::move(plugin_id), visible).second) {
            throw std::runtime_error("plugin window state value is invalid");
        }
    }
    return result;
}

using MonitorClock = std::chrono::steady_clock;

std::int64_t MonitorSecond(MonitorClock::time_point time) {
    return std::chrono::duration_cast<std::chrono::seconds>(time.time_since_epoch()).count();
}

// Keep the current partial second separate from the 60 completed seconds.
struct ActivityWindow {
    struct Bucket {
        std::int64_t second{-1};
        std::uint64_t count{};
        double milliseconds{};
    };
    std::array<Bucket, 61> buckets{};

    void Record(std::int64_t second, double elapsed) {
        if (second < 0) return;
        auto& bucket = buckets[static_cast<std::size_t>(second) % buckets.size()];
        if (bucket.second != second) bucket = {second};
        ++bucket.count;
        bucket.milliseconds += elapsed;
    }

    Bucket Read(std::int64_t second) const {
        if (second < 0) return {};
        const auto& bucket = buckets[static_cast<std::size_t>(second) % buckets.size()];
        return bucket.second == second ? bucket : Bucket{};
    }
};

struct CallbackMetrics {
    std::uint64_t calls{};
    std::uint64_t faults{};
    std::uint64_t slow_calls{};
    std::array<double, 512> milliseconds{};
    ActivityWindow activity;
    mutable std::shared_mutex mutex;
    mutable std::uint64_t cached_calls{};
    mutable CallbackMetricsView cached_statistics;

    void Record(double elapsed, bool fault, double slow_threshold, MonitorClock::time_point end) {
        std::scoped_lock lock(mutex);
        activity.Record(MonitorSecond(end), elapsed);
        milliseconds[calls % milliseconds.size()] = elapsed;
        ++calls;
        if (fault) ++faults;
        if (elapsed >= slow_threshold) ++slow_calls;
    }

    [[nodiscard]] CallbackMetricsView View(std::int64_t now) const {
        CallbackMetricsView result;
        std::array<double, 512> sorted;
        {
            std::scoped_lock lock(mutex);
            if (!calls) return result;
            result.calls = calls;
            result.faults = faults;
            result.slow_calls = slow_calls;
            result.calls_last_second = activity.Read(now - 1).count;
            auto& history = result.milliseconds_per_second;
            auto second = now - static_cast<std::int64_t>(history.size());
            for (float& value : history) value = static_cast<float>(activity.Read(second++).milliseconds);
            // History advances with the clock even when callbacks are idle;
            // distribution statistics only change when another sample arrives.
            if (cached_calls == calls) {
                result.p50_milliseconds = cached_statistics.p50_milliseconds;
                result.p95_milliseconds = cached_statistics.p95_milliseconds;
                result.p99_milliseconds = cached_statistics.p99_milliseconds;
                result.mean_milliseconds = cached_statistics.mean_milliseconds;
                result.peak_milliseconds = cached_statistics.peak_milliseconds;
                return result;
            }
            sorted = milliseconds;
        }
        const auto count = (std::min)(result.calls, sorted.size());
        const auto end = sorted.begin() + count;
        result.mean_milliseconds = std::accumulate(sorted.begin(), end, 0.0) / count;
        result.peak_milliseconds = *std::max_element(sorted.begin(), end);
        auto first = sorted.begin();
        const auto percentile = [&](double value) {
            const auto index = static_cast<std::size_t>(value * static_cast<double>(count - 1));
            const auto target = sorted.begin() + index;
            std::nth_element(first, target, end);
            first = target;
            return *target;
        };
        result.p50_milliseconds = percentile(0.50);
        result.p95_milliseconds = percentile(0.95);
        result.p99_milliseconds = percentile(0.99);
        {
            std::scoped_lock lock(mutex);
            if (cached_calls < result.calls) {
                cached_calls = result.calls;
                cached_statistics = result;
            }
        }
        return result;
    }
};

enum class UiStackEntryKind : std::uint8_t {
    Window,
    ScopedWindow,
    Child,
    Table,
    TabBar,
    TabItem,
    Menu,
    Popup,
    Font,
};

struct UiStackEntry final {
    UiStackEntryKind kind{UiStackEntryKind::Window};
    abc::UiResourceHandle resource{};
};

struct UiStackTracker final {
    std::vector<UiStackEntry> entries;
    bool mismatch{};

    [[nodiscard]] bool ReserveNext() noexcept {
        if (entries.size() == entries.max_size()) return false;
        try {
            entries.reserve(entries.size() + 1U);
        } catch (...) {
            return false;
        }
        return true;
    }

    void PushReserved(const UiStackEntry entry) noexcept { entries.push_back(entry); }

    [[nodiscard]] bool HasTop(
        const UiStackEntryKind kind,
        const abc::UiResourceHandle resource = {}) const noexcept {
        return !entries.empty() && entries.back().kind == kind &&
            (resource.id == 0 || entries.back().resource == resource);
    }

    [[nodiscard]] bool Consume(
        const UiStackEntryKind kind,
        const abc::UiResourceHandle resource = {}) noexcept {
        if (!HasTop(kind, resource)) {
            mismatch = true;
            return false;
        }
        entries.pop_back();
        return true;
    }

    void MarkMismatch() noexcept { mismatch = true; }

    void Reset() noexcept {
        entries.clear();
        mismatch = false;
    }
};

struct PluginUiProxyContext {
    const abi::UiServiceV1* service{};
    UiStackTracker* ui_stack{};
    std::shared_ptr<abc::PluginScope> scope;
    std::string plugin_id;
    std::uint64_t generation{};
    bool close_requested{};
    bool reopen_requested{};
    // on_draw runs for the overlay alone: the plugin's windows are closed, so
    // begin_window opens nothing and the matching end_window draws nothing.
    bool overlay_only{};
    bool persistent_only{};
    abc::UiResourceHandle presented{}, focus_next{};
    UiStackEntryKind window_begin_kind{UiStackEntryKind::Window};
    UiStackEntryKind window_end_kind{UiStackEntryKind::Window};
    abc::UiResourceHandle window_resource{};
};

void AppendHexIdentifier(std::string& destination, const std::string_view value) {
    constexpr char digits[] = "0123456789abcdef";
    destination.reserve(destination.size() + value.size() * 2U);
    for (const unsigned char byte : value) {
        destination.push_back(digits[byte >> 4U]);
        destination.push_back(digits[byte & 0x0fU]);
    }
}

std::string NamespacedPluginWindowTitle(
    const PluginUiProxyContext& context, const abi::StringViewV1 title) {
    const std::string_view raw = title.data == nullptr
        ? std::string_view{}
        : std::string_view(title.data, title.size);
    if (context.plugin_id.empty()) return std::string(raw);

    const std::size_t marker = raw.find("###");
    const std::string_view visible = marker == std::string_view::npos
        ? raw : raw.substr(0U, marker);
    const std::string_view local_id = marker == std::string_view::npos
        ? raw : raw.substr(marker + 3U);
    std::string result(visible);
    result += ABC_TEXT("###" ABC_BRAND_LOWER "-plugin:");
    AppendHexIdentifier(result, context.plugin_id);
    result.push_back(':');
    AppendHexIdentifier(result, local_id);
    return result;
}

class ScopedUiProxyWindowKind final {
public:
    ScopedUiProxyWindowKind(
        PluginUiProxyContext& context, const UiStackEntryKind kind,
        const abc::UiResourceHandle resource = {}) noexcept
        : context_(context),
          previous_begin_kind_(context.window_begin_kind),
          previous_end_kind_(context.window_end_kind),
          previous_resource_(context.window_resource) {
        context_.window_begin_kind = kind;
        context_.window_end_kind = kind;
        context_.window_resource = resource;
    }

    ~ScopedUiProxyWindowKind() {
        context_.window_begin_kind = previous_begin_kind_;
        context_.window_end_kind = previous_end_kind_;
        context_.window_resource = previous_resource_;
    }

    ScopedUiProxyWindowKind(const ScopedUiProxyWindowKind&) = delete;
    ScopedUiProxyWindowKind& operator=(const ScopedUiProxyWindowKind&) = delete;

private:
    PluginUiProxyContext& context_;
    UiStackEntryKind previous_begin_kind_;
    UiStackEntryKind previous_end_kind_;
    abc::UiResourceHandle previous_resource_;
};

PluginUiProxyContext* UiProxyContext(void* user) noexcept {
    return static_cast<PluginUiProxyContext*>(user);
}

abc::PluginScope::CallbackLease AcquireUiCallback(
    const PluginUiProxyContext* context) noexcept {
    if (context == nullptr || context->scope == nullptr ||
        !MatchesCallback(context->scope.get(), context->generation, false) ||
        g_log_thread_domain.Get() != abc::LogThreadDomain::Render) {
        return {};
    }
    return context->scope->AcquireCallback(context->generation);
}

abc::PluginScope::CallbackLease AcquireUiStateCallback(
    const PluginUiProxyContext* context) noexcept {
    if (context == nullptr || context->scope == nullptr ||
        !MatchesCallback(context->scope.get(), context->generation, false) ||
        (g_log_thread_domain.Get() != abc::LogThreadDomain::Render &&
         g_log_thread_domain.Get() != abc::LogThreadDomain::Game)) {
        return {};
    }
    return context->scope->AcquireCallback(context->generation);
}

template <typename Field>
bool HasUiField(const abi::UiServiceV1* service, std::size_t offset) noexcept {
    return service != nullptr && service->struct_size >= offset + sizeof(Field);
}

bool ReserveUiStackEntry(PluginUiProxyContext* context) noexcept {
    if (context == nullptr || context->ui_stack == nullptr) return false;
    if (context->ui_stack->ReserveNext()) return true;
    context->ui_stack->MarkMismatch();
    return false;
}

bool ConsumeUiStackEntry(
    PluginUiProxyContext* context, const UiStackEntryKind kind) noexcept {
    return context != nullptr && context->ui_stack != nullptr &&
        context->ui_stack->Consume(kind);
}

void ABC_CALL ProxySetNextWindowSize(
    void* user, float width, float height, std::uint32_t condition) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr && !context->overlay_only && context->service != nullptr &&
        context->service->set_next_window_size != nullptr) {
        context->service->set_next_window_size(
            context->service->user, width, height, condition);
    }
}

int ABC_CALL ProxyBeginWindow(
    void* user, abi::StringViewV1 title, int* open, std::uint32_t flags) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    if (context == nullptr || context->service == nullptr ||
        context->service->begin_window == nullptr || context->service->end_window == nullptr ||
        context->ui_stack == nullptr) {
        return 0;
    }
    if (!context->ui_stack->ReserveNext()) {
        context->ui_stack->MarkMismatch();
        return 0;
    }
    if (context->overlay_only) {
        // Still tracked, so the end_window a plugin always pairs with it balances.
        context->ui_stack->PushReserved({context->window_begin_kind, context->window_resource});
        return 0;
    }
    if (open != nullptr && context->reopen_requested) {
        *open = 1;
        context->reopen_requested = false;
    }
    const std::string scoped_title = NamespacedPluginWindowTitle(*context, title);
    const int result = context->service->begin_window(
        context->service->user,
        {scoped_title.data(), scoped_title.size()}, open, flags);
    context->ui_stack->PushReserved({context->window_begin_kind, context->window_resource});
    if (open != nullptr && *open == 0 &&
        context->window_begin_kind != UiStackEntryKind::ScopedWindow) {
        context->close_requested = true;
    }
    return result;
}

void ABC_CALL ProxyEndWindow(void* user) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr && context->service != nullptr &&
        context->service->end_window != nullptr && context->ui_stack != nullptr &&
        context->ui_stack->Consume(context->window_end_kind, context->window_resource) &&
        !context->overlay_only) {
        context->service->end_window(context->service->user);
    }
}

void ABC_CALL ProxyText(void* user, abi::StringViewV1 text) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr && context->service != nullptr && context->service->text != nullptr) {
        context->service->text(context->service->user, text);
    }
}

int ABC_CALL ProxyButton(
    void* user, abi::StringViewV1 label, float width, float height) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr && context->service != nullptr &&
            context->service->button != nullptr
        ? context->service->button(context->service->user, label, width, height)
        : 0;
}

int ABC_CALL ProxyDrawEntityBbox(
    void* user, const abi::EspCameraV1* camera,
    const abi::EspEntityBoundsV1* bounds, const abi::EspBoxStyleV1* style) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr && context->service != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::draw_entity_bbox)>(
                context->service, offsetof(abi::UiServiceV1, draw_entity_bbox)) &&
            context->service->draw_entity_bbox != nullptr
        ? context->service->draw_entity_bbox(context->service->user, camera, bounds, style)
        : 0;
}

int ABC_CALL ProxyCheckbox(void* user, abi::StringViewV1 label, int* value) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::checkbox)>(
                context->service, offsetof(abi::UiServiceV1, checkbox)) &&
            context->service->checkbox != nullptr
        ? context->service->checkbox(context->service->user, label, value) : 0;
}

int ABC_CALL ProxyCheckboxSquare(void* user, abi::StringViewV1 label, int* value) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::checkbox_square)>(
                context->service, offsetof(abi::UiServiceV1, checkbox_square)) &&
            context->service->checkbox_square != nullptr
        ? context->service->checkbox_square(context->service->user, label, value) : 0;
}

int ABC_CALL ProxySliderFloat(
    void* user, abi::StringViewV1 label, float* value, float minimum, float maximum) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::slider_float)>(
                context->service, offsetof(abi::UiServiceV1, slider_float)) &&
            context->service->slider_float != nullptr
        ? context->service->slider_float(context->service->user, label, value, minimum, maximum)
        : 0;
}

int ABC_CALL ProxyInputUInt32(
    void* user, abi::StringViewV1 label, std::uint32_t* value,
    std::uint32_t step, std::uint32_t step_fast) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::input_uint32)>(
                context->service, offsetof(abi::UiServiceV1, input_uint32)) &&
            context->service->input_uint32 != nullptr
        ? context->service->input_uint32(
              context->service->user, label, value, step, step_fast)
        : 0;
}

int ABC_CALL ProxyInputDouble(
    void* user, abi::StringViewV1 label, double* value, double step, double step_fast) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::input_double)>(
                context->service, offsetof(abi::UiServiceV1, input_double)) &&
            context->service->input_double != nullptr
        ? context->service->input_double(
              context->service->user, label, value, step, step_fast)
        : 0;
}

int ABC_CALL ProxyDeveloperModeEnabled(void* user) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiStateCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::developer_mode_enabled)>(
                context->service, offsetof(abi::UiServiceV1, developer_mode_enabled)) &&
            context->service->developer_mode_enabled != nullptr
        ? context->service->developer_mode_enabled(context->service->user)
        : 0;
}

int ABC_CALL ProxyInputText(
    void* user, abi::StringViewV1 label, char* buffer,
    std::size_t buffer_capacity, std::uint32_t flags) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::input_text)>(
                context->service, offsetof(abi::UiServiceV1, input_text)) &&
            context->service->input_text != nullptr
        ? context->service->input_text(
              context->service->user, label, buffer, buffer_capacity, flags)
        : 0;
}

int ABC_CALL ProxyButtonEnabled(
    void* user, abi::StringViewV1 label, float width, float height, int enabled) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::button_enabled)>(
                context->service, offsetof(abi::UiServiceV1, button_enabled)) &&
            context->service->button_enabled != nullptr
        ? context->service->button_enabled(
              context->service->user, label, width, height, enabled)
        : 0;
}

int ABC_CALL ProxyButtonSelected(
    void* user, abi::StringViewV1 label, float width, float height,
    int selected, int enabled) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::button_selected)>(
                context->service, offsetof(abi::UiServiceV1, button_selected)) &&
            context->service->button_selected != nullptr
        ? context->service->button_selected(
              context->service->user, label, width, height, selected, enabled)
        : 0;
}

int ABC_CALL ProxyColorEdit4(
    void* user, abi::StringViewV1 label, float rgba[4]) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::color_edit4)>(
                context->service, offsetof(abi::UiServiceV1, color_edit4)) &&
            context->service->color_edit4 != nullptr
        ? context->service->color_edit4(context->service->user, label, rgba) : 0;
}

int ABC_CALL ProxyDrawEntityBox3d(
    void* user, const abi::EspCameraV1* camera,
    const abi::EspEntityBoundsV1* bounds, const abi::EspBoxStyleV1* style) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::draw_entity_box3d)>(
                context->service, offsetof(abi::UiServiceV1, draw_entity_box3d)) &&
            context->service->draw_entity_box3d != nullptr
        ? context->service->draw_entity_box3d(context->service->user, camera, bounds, style)
        : 0;
}

int ABC_CALL ProxyDrawEntityLabel(
    void* user, const abi::EspCameraV1* camera,
    const abi::EspEntityBoundsV1* bounds, abi::StringViewV1 text,
    std::uint32_t color) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::draw_entity_label)>(
                context->service, offsetof(abi::UiServiceV1, draw_entity_label)) &&
            context->service->draw_entity_label != nullptr
        ? context->service->draw_entity_label(
              context->service->user, camera, bounds, text, color)
        : 0;
}

void ABC_CALL ProxySeparator(void* user) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::separator)>(
            context->service, offsetof(abi::UiServiceV1, separator)) &&
        context->service->separator != nullptr) {
        context->service->separator(context->service->user);
    }
}

int ABC_CALL ProxyBeginChild(
    void* user, abi::StringViewV1 id, float width, float height, std::uint32_t flags) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    if (context == nullptr ||
        !HasUiField<decltype(abi::UiServiceV1::begin_child)>(
            context->service, offsetof(abi::UiServiceV1, begin_child)) ||
        !HasUiField<decltype(abi::UiServiceV1::end_child)>(
            context->service, offsetof(abi::UiServiceV1, end_child)) ||
        context->service->begin_child == nullptr || context->service->end_child == nullptr ||
        !ReserveUiStackEntry(context)) {
        return 0;
    }
    const int result = context->service->begin_child(
        context->service->user, id, width, height, flags);
    // ImGui child regions require EndChild even when BeginChild returns false.
    context->ui_stack->PushReserved({UiStackEntryKind::Child});
    return result;
}

void ABC_CALL ProxyEndChild(void* user) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::end_child)>(
            context->service, offsetof(abi::UiServiceV1, end_child)) &&
        context->service->end_child != nullptr &&
        ConsumeUiStackEntry(context, UiStackEntryKind::Child)) {
        context->service->end_child(context->service->user);
    }
}

int ABC_CALL ProxyBeginTable(
    void* user, abi::StringViewV1 id, std::int32_t columns,
    std::uint32_t flags, float width, float height) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    if (context == nullptr ||
        !HasUiField<decltype(abi::UiServiceV1::begin_table)>(
            context->service, offsetof(abi::UiServiceV1, begin_table)) ||
        !HasUiField<decltype(abi::UiServiceV1::end_table)>(
            context->service, offsetof(abi::UiServiceV1, end_table)) ||
        context->service->begin_table == nullptr || context->service->end_table == nullptr ||
        !ReserveUiStackEntry(context)) {
        return 0;
    }
    const int result = context->service->begin_table(
        context->service->user, id, columns, flags, width, height);
    if (result != 0) context->ui_stack->PushReserved({UiStackEntryKind::Table});
    return result;
}

void ABC_CALL ProxyTableNextRow(void* user) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::table_next_row)>(
            context->service, offsetof(abi::UiServiceV1, table_next_row)) &&
        context->service->table_next_row != nullptr) {
        context->service->table_next_row(context->service->user);
    }
}

int ABC_CALL ProxyTableNextColumn(void* user) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::table_next_column)>(
                context->service, offsetof(abi::UiServiceV1, table_next_column)) &&
            context->service->table_next_column != nullptr
        ? context->service->table_next_column(context->service->user)
        : 0;
}

void ABC_CALL ProxyEndTable(void* user) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::end_table)>(
            context->service, offsetof(abi::UiServiceV1, end_table)) &&
        context->service->end_table != nullptr &&
        ConsumeUiStackEntry(context, UiStackEntryKind::Table)) {
        context->service->end_table(context->service->user);
    }
}

int ABC_CALL ProxyBeginTabBar(
    void* user, abi::StringViewV1 id, const std::uint32_t flags) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    if (context == nullptr ||
        !HasUiField<decltype(abi::UiServiceV1::begin_tab_bar)>(
            context->service, offsetof(abi::UiServiceV1, begin_tab_bar)) ||
        !HasUiField<decltype(abi::UiServiceV1::end_tab_bar)>(
            context->service, offsetof(abi::UiServiceV1, end_tab_bar)) ||
        context->service->begin_tab_bar == nullptr || context->service->end_tab_bar == nullptr ||
        !ReserveUiStackEntry(context)) {
        return 0;
    }
    const int result = context->service->begin_tab_bar(
        context->service->user, id, flags);
    if (result != 0) context->ui_stack->PushReserved({UiStackEntryKind::TabBar});
    return result;
}

int ABC_CALL ProxyBeginTabItem(
    void* user, abi::StringViewV1 label, int* open, const std::uint32_t flags,
    const int enabled) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    if (context == nullptr ||
        !HasUiField<decltype(abi::UiServiceV1::begin_tab_item)>(
            context->service, offsetof(abi::UiServiceV1, begin_tab_item)) ||
        !HasUiField<decltype(abi::UiServiceV1::end_tab_item)>(
            context->service, offsetof(abi::UiServiceV1, end_tab_item)) ||
        context->service->begin_tab_item == nullptr || context->service->end_tab_item == nullptr ||
        !ReserveUiStackEntry(context)) {
        return 0;
    }
    const int result = context->service->begin_tab_item(
        context->service->user, label, open, flags, enabled);
    if (result != 0) context->ui_stack->PushReserved({UiStackEntryKind::TabItem});
    return result;
}

void ABC_CALL ProxyEndTabItem(void* user) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::end_tab_item)>(
            context->service, offsetof(abi::UiServiceV1, end_tab_item)) &&
        context->service->end_tab_item != nullptr &&
        ConsumeUiStackEntry(context, UiStackEntryKind::TabItem)) {
        context->service->end_tab_item(context->service->user);
    }
}

void ABC_CALL ProxyEndTabBar(void* user) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::end_tab_bar)>(
            context->service, offsetof(abi::UiServiceV1, end_tab_bar)) &&
        context->service->end_tab_bar != nullptr &&
        ConsumeUiStackEntry(context, UiStackEntryKind::TabBar)) {
        context->service->end_tab_bar(context->service->user);
    }
}

int ABC_CALL ProxyBeginMenu(void* user, abi::StringViewV1 label, int enabled) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    if (context == nullptr ||
        !HasUiField<decltype(abi::UiServiceV1::begin_menu)>(
            context->service, offsetof(abi::UiServiceV1, begin_menu)) ||
        !HasUiField<decltype(abi::UiServiceV1::end_menu)>(
            context->service, offsetof(abi::UiServiceV1, end_menu)) ||
        context->service->begin_menu == nullptr || context->service->end_menu == nullptr ||
        !ReserveUiStackEntry(context)) {
        return 0;
    }
    const int result = context->service->begin_menu(
        context->service->user, label, enabled);
    if (result != 0) context->ui_stack->PushReserved({UiStackEntryKind::Menu});
    return result;
}

void ABC_CALL ProxyEndMenu(void* user) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::end_menu)>(
            context->service, offsetof(abi::UiServiceV1, end_menu)) &&
        context->service->end_menu != nullptr &&
        ConsumeUiStackEntry(context, UiStackEntryKind::Menu)) {
        context->service->end_menu(context->service->user);
    }
}

void ABC_CALL ProxyOpenPopup(void* user, abi::StringViewV1 id) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::open_popup)>(
            context->service, offsetof(abi::UiServiceV1, open_popup)) &&
        context->service->open_popup != nullptr) {
        context->service->open_popup(context->service->user, id);
    }
}

int ABC_CALL ProxyBeginPopupModal(
    void* user, abi::StringViewV1 id, int* open, std::uint32_t flags) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    if (context == nullptr ||
        !HasUiField<decltype(abi::UiServiceV1::begin_popup_modal)>(
            context->service, offsetof(abi::UiServiceV1, begin_popup_modal)) ||
        !HasUiField<decltype(abi::UiServiceV1::end_popup)>(
            context->service, offsetof(abi::UiServiceV1, end_popup)) ||
        context->service->begin_popup_modal == nullptr || context->service->end_popup == nullptr ||
        !ReserveUiStackEntry(context)) {
        return 0;
    }
    const int result = context->service->begin_popup_modal(
        context->service->user, id, open, flags);
    if (result != 0) context->ui_stack->PushReserved({UiStackEntryKind::Popup});
    return result;
}

void ABC_CALL ProxyEndPopup(void* user) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::end_popup)>(
            context->service, offsetof(abi::UiServiceV1, end_popup)) &&
        context->service->end_popup != nullptr &&
        ConsumeUiStackEntry(context, UiStackEntryKind::Popup)) {
        context->service->end_popup(context->service->user);
    }
}

void ABC_CALL ProxyCloseCurrentPopup(void* user) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::close_current_popup)>(
            context->service, offsetof(abi::UiServiceV1, close_current_popup)) &&
        context->service->close_current_popup != nullptr) {
        context->service->close_current_popup(context->service->user);
    }
}

int ABC_CALL ProxyFilterMatch(
    void* user, abi::StringViewV1 filter, abi::StringViewV1 value) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::filter_match)>(
                context->service, offsetof(abi::UiServiceV1, filter_match)) &&
            context->service->filter_match != nullptr
        ? context->service->filter_match(context->service->user, filter, value)
        : 0;
}

#if ABC_SDK_UI_HAS_BUTTON_OVER_LAST_ITEM
int ABC_CALL ProxyButtonOverLastItem(void* user, abi::StringViewV1 id) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::button_over_last_item)>(
                context->service, offsetof(abi::UiServiceV1, button_over_last_item)) &&
            context->service->button_over_last_item != nullptr
        ? context->service->button_over_last_item(context->service->user, id) : 0;
}
#endif


std::uint32_t ABC_CALL ProxyFrameState(void* user) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::frame_state)>(
                context->service, offsetof(abi::UiServiceV1, frame_state)) &&
            context->service->frame_state != nullptr
        ? context->service->frame_state(context->service->user)
        : 0;
}

void ABC_CALL ProxySetNextWindowSizeConstraints(
    void* user, const float minimum_width, const float minimum_height,
    const float maximum_width, const float maximum_height) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr && !context->overlay_only &&
        HasUiField<decltype(abi::UiServiceV1::set_next_window_size_constraints)>(
            context->service,
            offsetof(abi::UiServiceV1, set_next_window_size_constraints)) &&
        context->service->set_next_window_size_constraints != nullptr) {
        context->service->set_next_window_size_constraints(
            context->service->user, minimum_width, minimum_height,
            maximum_width, maximum_height);
    }
}

void ABC_CALL ProxyGetWindowSize(void* user, float* width, float* height) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::get_window_size)>(
            context->service, offsetof(abi::UiServiceV1, get_window_size)) &&
        context->service->get_window_size != nullptr) {
        context->service->get_window_size(context->service->user, width, height);
    }
}

void ABC_CALL ProxySameLine(
    void* user, const float offset_from_start_x, const float spacing) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::same_line)>(
            context->service, offsetof(abi::UiServiceV1, same_line)) &&
        context->service->same_line != nullptr) {
        context->service->same_line(
            context->service->user, offset_from_start_x, spacing);
    }
}

void ABC_CALL ProxySetCursorPosX(void* user, const float local_x) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::set_cursor_pos_x)>(
            context->service, offsetof(abi::UiServiceV1, set_cursor_pos_x)) &&
        context->service->set_cursor_pos_x != nullptr) {
        context->service->set_cursor_pos_x(context->service->user, local_x);
    }
}

int ABC_CALL ProxyTextLink(
    void* user, abi::StringViewV1 label, abi::StringViewV1 url) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::text_link)>(
                context->service, offsetof(abi::UiServiceV1, text_link)) &&
            context->service->text_link != nullptr
        ? context->service->text_link(context->service->user, label, url)
        : 0;
}

void ABC_CALL ProxyTextWrapped(void* user, abi::StringViewV1 text) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::text_wrapped)>(
            context->service, offsetof(abi::UiServiceV1, text_wrapped)) &&
        context->service->text_wrapped != nullptr) {
        context->service->text_wrapped(context->service->user, text);
    }
}

int ABC_CALL ProxyBeginChildAutoFitY(
    void* user, abi::StringViewV1 id, float width, float max_height) {
    auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    if (context == nullptr ||
        !HasUiField<decltype(abi::UiServiceV1::begin_child_auto_fit_y)>(
            context->service, offsetof(abi::UiServiceV1, begin_child_auto_fit_y)) ||
        !HasUiField<decltype(abi::UiServiceV1::end_child)>(
            context->service, offsetof(abi::UiServiceV1, end_child)) ||
        context->service->begin_child_auto_fit_y == nullptr || context->service->end_child == nullptr ||
        !ReserveUiStackEntry(context)) {
        return 0;
    }
    const int result = context->service->begin_child_auto_fit_y(
        context->service->user, id, width, max_height);
    context->ui_stack->PushReserved({UiStackEntryKind::Child});
    return result;
}

int ABC_CALL ProxySliderFloatEnabled(
    void* user, abi::StringViewV1 label, float* value, float minimum, float maximum, int enabled) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::slider_float_enabled)>(
                context->service, offsetof(abi::UiServiceV1, slider_float_enabled)) &&
            context->service->slider_float_enabled != nullptr
        ? context->service->slider_float_enabled(context->service->user, label, value, minimum, maximum, enabled)
        : 0;
}

void ABC_CALL ProxySetNextItemWidth(void* user, const float width) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::set_next_item_width)>(
            context->service, offsetof(abi::UiServiceV1, set_next_item_width)) &&
        context->service->set_next_item_width != nullptr) {
        context->service->set_next_item_width(context->service->user, width);
    }
}

template <typename Field>
bool HasUiOperation(const abi::UiServiceV1* service, std::size_t offset,
                    Field abi::UiServiceV1::* operation) noexcept {
    return HasUiField<Field>(service, offset) && (service->*operation) != nullptr;
}

void ABC_CALL ProxyOverlayViewportSize(void* user, float* width, float* height) {
    const auto* context = UiProxyContext(user);
    if (width != nullptr) *width = 0.0F;
    if (height != nullptr) *height = 0.0F;
    auto callback = AcquireUiCallback(context);
    const auto* service = context != nullptr ? context->service : nullptr;
    if ((context != nullptr && context->scope != nullptr && !callback) ||
        !HasUiOperation(service, offsetof(abi::UiServiceV1, overlay_viewport_size),
                        &abi::UiServiceV1::overlay_viewport_size)) return;
    service->overlay_viewport_size(service->user, width, height);
}

int ABC_CALL ProxyOverlayGlass(void* user, float x, float y, float width, float height,
    const abi::UiGlassStyleV1* style) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    const auto* service = context != nullptr ? context->service : nullptr;
    if ((context != nullptr && context->scope != nullptr && !callback) ||
        !HasUiOperation(service, offsetof(abi::UiServiceV1, overlay_glass),
                        &abi::UiServiceV1::overlay_glass)) return 0;
    return service->overlay_glass(service->user, x, y, width, height, style);
}

void ABC_CALL ProxyOverlayRectFilled(void* user, float x, float y, float width,
    float height, std::uint32_t color, float rounding) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    const auto* service = context != nullptr ? context->service : nullptr;
    if ((context != nullptr && context->scope != nullptr && !callback) ||
        !HasUiOperation(service, offsetof(abi::UiServiceV1, overlay_rect_filled),
                        &abi::UiServiceV1::overlay_rect_filled)) return;
    service->overlay_rect_filled(service->user, x, y, width, height, color, rounding);
}

void ABC_CALL ProxyOverlayLine(void* user, float x0, float y0, float x1, float y1,
    std::uint32_t color, float thickness) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    const auto* service = context != nullptr ? context->service : nullptr;
    if ((context != nullptr && context->scope != nullptr && !callback) ||
        !HasUiOperation(service, offsetof(abi::UiServiceV1, overlay_line),
                        &abi::UiServiceV1::overlay_line)) return;
    service->overlay_line(service->user, x0, y0, x1, y1, color, thickness);
}

void ABC_CALL ProxyOverlayCircle(void* user, float center_x, float center_y,
    float radius, std::uint32_t color, float thickness) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    const auto* service = context != nullptr ? context->service : nullptr;
    if ((context != nullptr && context->scope != nullptr && !callback) ||
        !HasUiOperation(service, offsetof(abi::UiServiceV1, overlay_circle),
                        &abi::UiServiceV1::overlay_circle)) return;
    service->overlay_circle(service->user, center_x, center_y, radius, color, thickness);
}

void ABC_CALL ProxyOverlayRingSector(void* user, float center_x, float center_y,
    float inner_radius, float outer_radius, float angle_start, float angle_end,
    std::uint32_t color) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    const auto* service = context != nullptr ? context->service : nullptr;
    if ((context != nullptr && context->scope != nullptr && !callback) ||
        !HasUiOperation(service, offsetof(abi::UiServiceV1, overlay_ring_sector),
                        &abi::UiServiceV1::overlay_ring_sector)) return;
    service->overlay_ring_sector(service->user, center_x, center_y, inner_radius,
        outer_radius, angle_start, angle_end, color);
}

void ABC_CALL ProxyOverlayMeasureText(
    void* user, abi::StringViewV1 text, float font_size, float* width, float* height) {
    const auto* context = UiProxyContext(user);
    if (width != nullptr) *width = 0.0F;
    if (height != nullptr) *height = 0.0F;
    auto callback = AcquireUiCallback(context);
    const auto* service = context != nullptr ? context->service : nullptr;
    if ((context != nullptr && context->scope != nullptr && !callback) ||
        !HasUiOperation(service, offsetof(abi::UiServiceV1, overlay_measure_text),
                        &abi::UiServiceV1::overlay_measure_text)) return;
    service->overlay_measure_text(service->user, text, font_size, width, height);
}

void ABC_CALL ProxyOverlayText(void* user, float x, float y, abi::StringViewV1 text,
    std::uint32_t color, float font_size) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    const auto* service = context != nullptr ? context->service : nullptr;
    if ((context != nullptr && context->scope != nullptr && !callback) ||
        !HasUiOperation(service, offsetof(abi::UiServiceV1, overlay_text),
                        &abi::UiServiceV1::overlay_text)) return;
    service->overlay_text(service->user, x, y, text, color, font_size);
}

// Appended after the overlay tail, so it is published on its own.
int ABC_CALL ProxyOverlayGlassRingSector(void* user, float center_x, float center_y,
    float inner_radius, float outer_radius, float angle_start, float angle_end,
    const abi::UiGlassStyleV1* style) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    const auto* service = context != nullptr ? context->service : nullptr;
    if ((context != nullptr && context->scope != nullptr && !callback) ||
        !HasUiOperation(service, offsetof(abi::UiServiceV1, overlay_glass_ring_sector),
                        &abi::UiServiceV1::overlay_glass_ring_sector)) return 0;
    return service->overlay_glass_ring_sector(service->user, center_x, center_y,
        inner_radius, outer_radius, angle_start, angle_end, style);
}

int ABC_CALL ProxyDrawScreenPrimitives(
    void* user, const abi::UiScreenPrimitiveV1* primitives,
    const std::size_t count) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr && context->service != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::draw_screen_primitives)>(
                context->service,
                offsetof(abi::UiServiceV1, draw_screen_primitives)) &&
            context->service->draw_screen_primitives != nullptr
        ? context->service->draw_screen_primitives(
              context->service->user, primitives, count)
        : 0;
}

#if ABC_SDK_UI_HAS_LAYOUT
int ABC_CALL ProxyGetLayoutMetrics(void* user, abi::UiLayoutMetricsV1* metrics) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return 0;
    return context != nullptr && context->service != nullptr &&
            HasUiField<decltype(abi::UiServiceV1::get_layout_metrics)>(
                context->service, offsetof(abi::UiServiceV1, get_layout_metrics)) &&
            context->service->get_layout_metrics != nullptr
        ? context->service->get_layout_metrics(context->service->user, metrics) : 0;
}
#endif


#if ABC_SDK_UI_HAS_LAYOUT
void ABC_CALL ProxyDrawScreenText(void* user, float x, float y, abi::StringViewV1 text,
    std::uint32_t color, float font_size) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr && context->service != nullptr &&
        HasUiField<decltype(abi::UiServiceV1::draw_screen_text)>(
            context->service, offsetof(abi::UiServiceV1, draw_screen_text)) &&
        context->service->draw_screen_text != nullptr)
        context->service->draw_screen_text(context->service->user, x, y, text, color, font_size);
}
#endif


#if ABC_SDK_UI_HAS_COMBO || ABC_SDK_UI_HAS_ITEM_DRAWING
template <typename Field, typename... Args>
int ForwardUiOperation(void* user, std::size_t offset,
    Field abi::UiServiceV1::* operation, Args... args) {
    const auto* context = UiProxyContext(user);
    auto callback = AcquireUiCallback(context);
    const auto* service = context != nullptr ? context->service : nullptr;
    if ((context && context->scope && !callback) || !HasUiOperation(service, offset, operation))
        return 0;
    return (service->*operation)(service->user, args...);
}
#endif

#if ABC_SDK_UI_HAS_COMBO
int ABC_CALL ProxyCombo(void* user, abi::StringViewV1 label,
    const abi::StringViewV1* items, std::size_t item_count, std::size_t* selected_index) {
    return ForwardUiOperation(user, offsetof(abi::UiServiceV1, combo),
        &abi::UiServiceV1::combo, label, items, item_count, selected_index);
}
#endif

#if ABC_SDK_UI_HAS_ITEM_DRAWING
int ABC_CALL ProxyItemHoverFraction(void* user, float* fraction) {
    return ForwardUiOperation(user, offsetof(abi::UiServiceV1, item_hover_fraction),
        &abi::UiServiceV1::item_hover_fraction, fraction);
}

int ABC_CALL ProxyDrawItemPrimitives(void* user,
    const abi::UiScreenPrimitiveV1* primitives, std::size_t count) {
    return ForwardUiOperation(user, offsetof(abi::UiServiceV1, draw_item_primitives),
        &abi::UiServiceV1::draw_item_primitives, primitives, count);
}

int ABC_CALL ProxyItemPointer(void* user, float* x, float* y, std::int32_t* pressed) {
    return ForwardUiOperation(user, offsetof(abi::UiServiceV1, item_pointer),
        &abi::UiServiceV1::item_pointer, x, y, pressed);
}
#endif

abi::UiServiceV1 MakeUiProxy(PluginUiProxyContext* context) noexcept {
    abi::UiServiceV1 proxy{
        sizeof(abi::UiServiceV1), abi::kUI_SERVICE_V1_VERSION,
        context,
        ProxySetNextWindowSize, ProxyBeginWindow, ProxyEndWindow, ProxyText, ProxyButton,
        ProxyDrawEntityBbox, ProxyCheckbox, ProxySliderFloat, ProxyColorEdit4,
        ProxyDrawEntityBox3d, ProxyDrawEntityLabel,
        ProxySeparator, ProxyBeginChild, ProxyEndChild, ProxyBeginTable,
        ProxyTableNextRow, ProxyTableNextColumn, ProxyEndTable, ProxyBeginMenu,
        ProxyEndMenu, ProxyOpenPopup, ProxyBeginPopupModal, ProxyEndPopup,
        ProxyCloseCurrentPopup, ProxyFilterMatch, ProxyFrameState,
        ProxySetNextWindowSizeConstraints, ProxyGetWindowSize, ProxyInputUInt32, ProxyInputDouble,
        ProxyDeveloperModeEnabled, ProxyInputText, ProxyButtonEnabled,
        ProxySameLine, ProxySetCursorPosX, ProxyTextLink,
        ProxyBeginTabBar, ProxyBeginTabItem, ProxyEndTabItem, ProxyEndTabBar,
        nullptr, nullptr, nullptr};
    if (context == nullptr || context->service == nullptr) {
        proxy.struct_size = offsetof(abi::UiServiceV1, user) + sizeof(proxy.user);
        return proxy;
    }

    const std::size_t advertised_size = (std::min)(
        static_cast<std::size_t>(context->service->struct_size), sizeof(proxy));
    if (!HasUiOperation(context->service, offsetof(abi::UiServiceV1, same_line),
                        &abi::UiServiceV1::same_line))
        proxy.same_line = nullptr;
    if (!HasUiOperation(context->service, offsetof(abi::UiServiceV1, set_cursor_pos_x),
                        &abi::UiServiceV1::set_cursor_pos_x))
        proxy.set_cursor_pos_x = nullptr;
    if (!HasUiOperation(context->service, offsetof(abi::UiServiceV1, text_link),
                        &abi::UiServiceV1::text_link))
        proxy.text_link = nullptr;
    if (!HasUiOperation(context->service, offsetof(abi::UiServiceV1, begin_tab_bar),
                        &abi::UiServiceV1::begin_tab_bar))
        proxy.begin_tab_bar = nullptr;
    if (!HasUiOperation(context->service, offsetof(abi::UiServiceV1, begin_tab_item),
                        &abi::UiServiceV1::begin_tab_item))
        proxy.begin_tab_item = nullptr;
    if (!HasUiOperation(context->service, offsetof(abi::UiServiceV1, end_tab_item),
                        &abi::UiServiceV1::end_tab_item))
        proxy.end_tab_item = nullptr;
    if (!HasUiOperation(context->service, offsetof(abi::UiServiceV1, end_tab_bar),
                        &abi::UiServiceV1::end_tab_bar))
        proxy.end_tab_bar = nullptr;
    if (HasUiField<decltype(abi::UiServiceV1::text_wrapped)>(
            context->service, offsetof(abi::UiServiceV1, text_wrapped)) &&
        context->service->text_wrapped != nullptr) {
        proxy.text_wrapped = ProxyTextWrapped;
    }
    if (HasUiField<decltype(abi::UiServiceV1::begin_child_auto_fit_y)>(
            context->service, offsetof(abi::UiServiceV1, begin_child_auto_fit_y)) &&
        context->service->begin_child_auto_fit_y != nullptr) {
        proxy.begin_child_auto_fit_y = ProxyBeginChildAutoFitY;
    }
    if (HasUiField<decltype(abi::UiServiceV1::slider_float_enabled)>(
            context->service, offsetof(abi::UiServiceV1, slider_float_enabled)) &&
        context->service->slider_float_enabled != nullptr) {
        proxy.slider_float_enabled = ProxySliderFloatEnabled;
    }
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, set_next_item_width),
                       &abi::UiServiceV1::set_next_item_width))
        proxy.set_next_item_width = ProxySetNextItemWidth;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, overlay_viewport_size),
                       &abi::UiServiceV1::overlay_viewport_size))
        proxy.overlay_viewport_size = ProxyOverlayViewportSize;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, overlay_glass),
                       &abi::UiServiceV1::overlay_glass))
        proxy.overlay_glass = ProxyOverlayGlass;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, overlay_rect_filled),
                       &abi::UiServiceV1::overlay_rect_filled))
        proxy.overlay_rect_filled = ProxyOverlayRectFilled;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, overlay_line),
                       &abi::UiServiceV1::overlay_line))
        proxy.overlay_line = ProxyOverlayLine;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, overlay_circle),
                       &abi::UiServiceV1::overlay_circle))
        proxy.overlay_circle = ProxyOverlayCircle;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, overlay_ring_sector),
                       &abi::UiServiceV1::overlay_ring_sector))
        proxy.overlay_ring_sector = ProxyOverlayRingSector;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, overlay_measure_text),
                       &abi::UiServiceV1::overlay_measure_text))
        proxy.overlay_measure_text = ProxyOverlayMeasureText;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, overlay_text),
                       &abi::UiServiceV1::overlay_text))
        proxy.overlay_text = ProxyOverlayText;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, overlay_glass_ring_sector),
                       &abi::UiServiceV1::overlay_glass_ring_sector))
        proxy.overlay_glass_ring_sector = ProxyOverlayGlassRingSector;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, draw_screen_primitives),
                       &abi::UiServiceV1::draw_screen_primitives))
        proxy.draw_screen_primitives = ProxyDrawScreenPrimitives;
    if (HasUiField<decltype(abi::UiServiceV1::checkbox_square)>(
            context->service, offsetof(abi::UiServiceV1, checkbox_square)) &&
        context->service->checkbox_square != nullptr) {
        proxy.checkbox_square = ProxyCheckboxSquare;
    }
    if (HasUiField<decltype(abi::UiServiceV1::button_selected)>(
            context->service, offsetof(abi::UiServiceV1, button_selected)) &&
        context->service->button_selected != nullptr) {
        proxy.button_selected = ProxyButtonSelected;
    }
#if ABC_SDK_UI_HAS_LAYOUT
    if (HasUiField<decltype(abi::UiServiceV1::get_layout_metrics)>(
            context->service, offsetof(abi::UiServiceV1, get_layout_metrics)) &&
        context->service->get_layout_metrics != nullptr) {
        proxy.get_layout_metrics = ProxyGetLayoutMetrics;
    }
    if (HasUiField<decltype(abi::UiServiceV1::draw_screen_text)>(
            context->service, offsetof(abi::UiServiceV1, draw_screen_text)) &&
        context->service->draw_screen_text != nullptr) {
        proxy.draw_screen_text = ProxyDrawScreenText;
    }
#endif
#if ABC_SDK_UI_HAS_BUTTON_OVER_LAST_ITEM
    if (HasUiField<decltype(abi::UiServiceV1::button_over_last_item)>(
            context->service, offsetof(abi::UiServiceV1, button_over_last_item)) &&
        context->service->button_over_last_item != nullptr) {
        proxy.button_over_last_item = ProxyButtonOverLastItem;
    }
#endif
#if ABC_SDK_UI_HAS_COMBO
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, combo), &abi::UiServiceV1::combo))
        proxy.combo = ProxyCombo;
#endif
#if ABC_SDK_UI_HAS_ITEM_DRAWING
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, item_hover_fraction),
                       &abi::UiServiceV1::item_hover_fraction))
        proxy.item_hover_fraction = ProxyItemHoverFraction;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, draw_item_primitives),
                       &abi::UiServiceV1::draw_item_primitives))
        proxy.draw_item_primitives = ProxyDrawItemPrimitives;
    if (HasUiOperation(context->service, offsetof(abi::UiServiceV1, item_pointer),
                       &abi::UiServiceV1::item_pointer))
        proxy.item_pointer = ProxyItemPointer;
#endif
    proxy.struct_size = static_cast<std::uint32_t>(advertised_size);
    return proxy;
}

const char* LevelName(abi::CoreLogLevelV1 level) {
    switch (level) {
    case abi::kCORE_LOG_LEVEL_V1_TRACE: return "trace";
    case abi::kCORE_LOG_LEVEL_V1_INFO: return "info";
    case abi::kCORE_LOG_LEVEL_V1_WARNING: return "warning";
    case abi::kCORE_LOG_LEVEL_V1_ERROR: return "error";
    default: return "unknown";
    }
}

abc::LogLevel StructuredLevel(abi::CoreLogLevelV1 level) noexcept {
    switch (level) {
    case abi::kCORE_LOG_LEVEL_V1_TRACE: return abc::LogLevel::Trace;
    case abi::kCORE_LOG_LEVEL_V1_INFO: return abc::LogLevel::Info;
    case abi::kCORE_LOG_LEVEL_V1_WARNING: return abc::LogLevel::Warning;
    case abi::kCORE_LOG_LEVEL_V1_ERROR: return abc::LogLevel::Error;
    default: return abc::LogLevel::Info;
    }
}

std::string StatusMessage(std::string_view stage, const abi::StatusV1& status) {
    std::string detail = std::string(stage) + " failed: code=" + std::to_string(status.code);
    const char* code_name = "unknown";
    switch (status.code) {
    case abi::kSTATUS_V1_OK: code_name = "ok"; break;
    case abi::kSTATUS_V1_INVALID_ARGUMENT: code_name = "invalid-argument"; break;
    case abi::kSTATUS_V1_UNAVAILABLE: code_name = "unavailable"; break;
    case abi::kSTATUS_V1_NOT_FOUND: code_name = "not-found"; break;
    case abi::kSTATUS_V1_BUFFER_TOO_SMALL: code_name = "buffer-too-small"; break;
    case abi::kSTATUS_V1_FAILED: code_name = "failed"; break;
    case abi::kSTATUS_V1_TIMEOUT: code_name = "timeout"; break;
    case abi::kSTATUS_V1_PERMISSION_DENIED: code_name = "permission-denied"; break;
    case abi::kSTATUS_V1_CONFLICT: code_name = "conflict"; break;
    case abi::kSTATUS_V1_CANCELLED: code_name = "cancelled"; break;
    default: break;
    }
    detail += " (" + std::string(code_name) + ")";
    if (status.message.data != nullptr && status.message.size != 0) {
        detail += ", message=" + std::string(status.message.data, status.message.size);
    }
    return detail;
}

void HostLog(abi::CoreLogLevelV1 level, const char* message) {
    const auto* frame = g_callback_frame.Get();
    abc::PluginScope::CallbackLease callback;
    if (frame && frame->scope) {
        callback = frame->lifecycle ? frame->scope->AcquireLifecycleLease(frame->generation)
                                    : frame->scope->AcquireCallback(frame->generation);
        if (!callback) return;
    }
    if (g_manager != nullptr) g_manager->Log(level, message == nullptr ? "" : message);
}

const abc::CoreMemoryServices* HostMemoryServices() noexcept {
    return g_manager == nullptr ? nullptr : &g_manager->MemoryServices();
}

bool ReadHostMemory(
    const std::uintptr_t address, void* const destination, const std::size_t size) {
    const auto* services = HostMemoryServices();
    return services != nullptr && services->memory != nullptr &&
        services->memory->ReadMemoryInto(address, destination, size);
}

bool WriteHostMemory(
    const std::uintptr_t address, const void* const source, const std::size_t size) {
    const auto* services = HostMemoryServices();
    return services != nullptr && services->memory != nullptr &&
        services->memory->WriteMemory(address, source, size);
}

abi::StatusV1 StatusV1(std::uint32_t code, const char* message = nullptr) {
    return {code, 0, {message, message == nullptr ? 0 : std::strlen(message)}};
}

bool ValidPluginStateId(const std::string_view id) noexcept {
    if (id.size() < 3 || id.size() > 255) return false;
    bool saw_separator{};
    std::size_t segment_size{};
    bool previous_hyphen{};
    for (const char character : id) {
        if (character == '.') {
            if (segment_size == 0 || previous_hyphen) return false;
            saw_separator = true;
            segment_size = 0;
            previous_hyphen = false;
            continue;
        }
        const bool alpha_numeric =
            (character >= 'a' && character <= 'z') ||
            (character >= '0' && character <= '9');
        if (!alpha_numeric && character != '-') return false;
        if (segment_size == 0 && character == '-') return false;
        if (++segment_size > 63) return false;
        previous_hyphen = character == '-';
    }
    return saw_separator && segment_size != 0 && !previous_hyphen;
}

struct JsonNode final {
    std::shared_ptr<nlohmann::json> root;
    nlohmann::json* value{};
};

struct WebCallbackBinding final {
    std::shared_ptr<abc::PluginScope> scope;
    std::uint64_t generation{};
    abi::WebCallbackV1 callback{};
    void* callback_user{};
};

struct PluginServiceContext {
    mutable std::mutex log_mutex;
    ActivityWindow log_activity;
    struct ExtensionContext {
        std::shared_ptr<IPluginServiceExtension> extension;
        std::shared_ptr<void> context;
    };
    std::vector<ExtensionContext> extensions;
    PluginManager* manager{};
    PluginUiProxyContext* ui_proxy_context{};
    UiStackTracker* ui_stack{};
    std::string plugin_id;
    std::uint64_t generation{};
    std::filesystem::path package_directory;
    std::filesystem::path profile_package_directory;
    std::string profile_variant;
    std::filesystem::path state_directory;
    std::filesystem::path configuration_directory;
    std::shared_ptr<abc::PluginScope> scope;
    abc::PluginCapabilityGrant capabilities;
    abc::ScopedPlatformServices* platform{};
    abc::IpcRegistry* ipc{};
    std::vector<std::string> ipc_dependencies;
    abc::Locale localization_locale{abc::Locale::EnUs};
    std::shared_ptr<const abc::PluginCatalog> localization_catalog;
    std::atomic_bool localization_fallback_logged{};
    abi::CoreServiceV1 core{};
    abi::PluginStateServiceV1 plugin_state{};
    abi::ConfigServiceV1 config{};
    abi::StorageServiceV1 storage{};
    abi::JsonServiceV1 json{};
    abi::ProfileServiceV1 profile{};
    abi::RuntimeInfoServiceV1 runtime_info{};
    abi::LocalizationServiceV1 localization{};
    abi::DiagnosticsServiceV1 diagnostics{};
    abi::SchedulerServiceV1 scheduler{};
    abi::GameLifecycleServiceV1 game_lifecycle{};
    abi::IpcServiceV1 ipc_service{};
    abi::CommandsServiceV1 commands{};
    abi::WebServiceV1 web{};
    abi::WebSocketServiceV1 websocket{};
    abi::NotificationsServiceV1 notifications{};
    abi::SignatureServiceV1 signature{};
    abi::SignatureServiceV2 signature_v2{};
    abi::SignatureServiceV3 signature_v3{};
    abi::HookServiceV1 hook{};
    abi::HookServiceV2 hook_v2{};
    abi::PatchServiceV1 patch{};
    const abi::UiServiceV1* ui{};
    abc::IPluginUiResourceRegistry* ui_resources{};
    abc::IPluginInputService* input{};
    abi::WindowServiceV1 window{};
    abi::FontServiceV1 font{};
    abi::TextureServiceV1 texture{};
#if ABC_SDK_HAS_GPU_TEXTURE
    abi::GpuTextureServiceV1 gpu_texture{};
#endif
    std::atomic<std::uint64_t> next_gpu_texture_identity{1};
    abi::InputServiceV1 input_service{};
#if ABC_SDK_HAS_MCP && ABC_ENABLE_MCP
    abc::McpService* mcp{};
    abi::McpServiceV1 mcp_service{};
#endif
    std::mutex json_mutex;
    std::unordered_map<std::uint64_t, JsonNode> json_nodes;
    std::vector<abc::UiResourceHandle> open_windows;
    std::vector<abc::UiResourceHandle> pushed_fonts;
};

abc::PluginScope::CallbackLease AcquireServiceCallback(
    const PluginServiceContext* context) noexcept {
    if (context == nullptr || context->scope == nullptr) return {};
    const bool is_active_lifecycle_callback =
        MatchesCallback(context->scope.get(), context->generation, true);
    return is_active_lifecycle_callback
        ? context->scope->AcquireLifecycleLease(context->generation)
        : context->scope->AcquireCallback(context->generation);
}

bool ValidServiceContext(const PluginServiceContext* context) noexcept {
    return context != nullptr && context->manager == g_manager &&
        context->scope != nullptr &&
        context->generation == context->scope->Generation() &&
        context->plugin_id == context->scope->Owner();
}

bool IsActiveDrawResourceCallback(const PluginServiceContext& context) noexcept {
    return context.scope != nullptr &&
        MatchesCallback(context.scope.get(), context.generation, false) &&
        g_log_thread_domain.Get() == abc::LogThreadDomain::Render;
}

bool IsSynchronousStateIoForbidden() noexcept {
    return g_log_thread_domain.Get() == abc::LogThreadDomain::Game ||
        g_log_thread_domain.Get() == abc::LogThreadDomain::Render;
}

bool IsLifecycleOrWorkerCallback(const PluginServiceContext& context) noexcept {
    const auto domain = g_log_thread_domain.Get();
    if (domain == abc::LogThreadDomain::Lifecycle ||
        domain == abc::LogThreadDomain::Worker) return true;
    return domain == abc::LogThreadDomain::Unknown &&
        (MatchesCallback(context.scope.get(), context.generation, true) ||
         (context.platform != nullptr && context.platform->IsWorkerThread()));
}

abc::ScopedPluginServiceOwner ScopedPlatformOwner(
    const PluginServiceContext& context) {
    return {context.scope, context.state_directory, context.configuration_directory};
}

abc::IpcPluginOwner IpcOwner(const PluginServiceContext& context) {
    return {context.scope, context.ipc_dependencies};
}

abc::IpcCallingDomain CurrentIpcDomain() noexcept {
    switch (g_log_thread_domain.Get()) {
    case abc::LogThreadDomain::Lifecycle: return abc::IpcCallingDomain::Lifecycle;
    case abc::LogThreadDomain::Worker: return abc::IpcCallingDomain::Worker;
    case abc::LogThreadDomain::Game: return abc::IpcCallingDomain::Game;
    case abc::LogThreadDomain::Render: return abc::IpcCallingDomain::Render;
    default: return abc::IpcCallingDomain::Unknown;
    }
}

template <typename Callback>
abi::StatusV1 InvokeScopedPlatform(void* user, Callback&& callback) noexcept {
    auto* context = static_cast<PluginServiceContext*>(user);
    if (!ValidServiceContext(context) || context->platform == nullptr) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    }
    auto lease = AcquireServiceCallback(context);
    if (!lease) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    try {
        return callback(*context);
    } catch (...) {
        return StatusV1(abi::kSTATUS_V1_FAILED, "scoped platform service failed");
    }
}

// EndHookCallback is the completion half of an already-issued hook lease.
// Acquiring another ordinary callback lease here deadlocks stop: the host has
// already frozen new callback sources while it waits for the outstanding hook
// lease to end. The platform service validates the callback-lease owner and
// generation before releasing it.
template <typename Callback>
abi::StatusV1 InvokeHookCallbackCompletion(
    void* user, Callback&& callback) noexcept {
    auto* context = static_cast<PluginServiceContext*>(user);
    if (!ValidServiceContext(context) || context->platform == nullptr) {
        return StatusV1(
            abi::kSTATUS_V1_INVALID_ARGUMENT,
            "plugin service context is invalid");
    }
    try {
        return callback(*context);
    } catch (...) {
        return StatusV1(
            abi::kSTATUS_V1_FAILED,
            "hook callback completion failed");
    }
}

template <typename Callback>
abi::StatusV1 InvokeStateIoService(void* user, Callback&& callback) noexcept {
    if (IsSynchronousStateIoForbidden()) {
        return StatusV1(
            abi::kSTATUS_V1_UNAVAILABLE,
            "plugin state I/O is unavailable from game or render callbacks");
    }
    return InvokeScopedPlatform(user, std::forward<Callback>(callback));
}

template <typename Callback>
abi::StatusV1 InvokeUiResourceService(void* user, Callback&& callback) noexcept {
    auto* context = static_cast<PluginServiceContext*>(user);
    if (!ValidServiceContext(context) || context->ui_resources == nullptr) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin resource context is invalid");
    }
    auto lease = AcquireServiceCallback(context);
    if (!lease) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    try {
        return callback(*context);
    } catch (...) {
        return StatusV1(abi::kSTATUS_V1_FAILED, "plugin resource service failed");
    }
}

std::string_view ServiceString(const abi::StringViewV1 value) noexcept;

bool ValidGenerationHandle(
    const PluginServiceContext& context, const abi::GenerationHandleV1 handle) noexcept {
    return handle.id != 0 && handle.generation == context.generation;
}

abc::UiResourceHandle UiHandle(const abi::GenerationHandleV1 handle) noexcept {
    return {handle.id};
}

std::optional<abc::UiResourceSnapshot> FindUiResource(
    const PluginServiceContext& context, const abi::GenerationHandleV1 handle,
    const abc::UiResourceKind kind) {
    if (!ValidGenerationHandle(context, handle)) return std::nullopt;
    // All three services share the same lease table and opaque handle format.
    auto state = context.ui_resources->ResourceState(context.scope, UiHandle(handle));
    if (!state || state->kind != kind) return std::nullopt;
    return state;
}

bool ReleaseUiResource(
    PluginServiceContext& context, const abi::GenerationHandleV1 handle,
    const abc::UiResourceKind kind) {
    return FindUiResource(context, handle, kind) &&
        context.ui_resources->Release(context.scope, UiHandle(handle));
}

abi::GenerationHandleV1 GenerationHandle(
    const PluginServiceContext& context, const abc::UiResourceHandle handle) noexcept {
    return {handle.id, context.generation};
}

constexpr std::uint32_t kHostWindowNoCollapse = 1U << 5U;
constexpr std::uint32_t kHostWindowNoSavedSettings = 1U << 8U;
constexpr std::uint32_t kHostWindowFirstUse = 4U;

std::uint32_t ToHostUiWindowFlags(const std::uint32_t flags) noexcept {
    std::uint32_t result{};
    if ((flags & abi::kWINDOW_V1_NO_COLLAPSE) != 0) result |= kHostWindowNoCollapse;
    if ((flags & abi::kWINDOW_V1_NO_SAVED_SETTINGS) != 0) {
        result |= kHostWindowNoSavedSettings;
    }
    return result;
}

std::uint32_t ToInputCaptureFlags(const abc::InputCaptureFlags flags) noexcept {
    std::uint32_t result{};
    if (abc::HasCaptureFlag(flags, abc::InputCaptureFlag::Mouse)) {
        result |= abi::kINPUT_CAPTURE_V1_MOUSE;
    }
    if (abc::HasCaptureFlag(flags, abc::InputCaptureFlag::Keyboard)) {
        result |= abi::kINPUT_CAPTURE_V1_KEYBOARD;
    }
    if (abc::HasCaptureFlag(flags, abc::InputCaptureFlag::Text)) {
        result |= abi::kINPUT_CAPTURE_V1_TEXT;
    }
    return result;
}

void PopulateInputSnapshot(
    const abc::InputSnapshot& source, abi::InputSnapshotV1& destination) noexcept {
    destination = {};
    destination.struct_size = sizeof(destination);
    destination.modifiers = source.modifiers;
    destination.sequence = source.sequence;
    destination.timestamp_milliseconds = source.timestamp_milliseconds;
    destination.mouse_x = source.mouse_x;
    destination.mouse_y = source.mouse_y;
    destination.mouse_wheel = source.mouse_wheel_delta;
    for (std::size_t index = 1; index < source.keys.size(); ++index) {
        if (source.keys[index]) destination.keys[index / 8U] |= static_cast<std::uint8_t>(1U << (index % 8U));
    }
    for (std::size_t index{}; index < source.mouse_buttons.size(); ++index) {
        if (source.mouse_buttons[index]) {
            destination.mouse_buttons |= static_cast<std::uint8_t>(1U << index);
        }
    }
}

struct PackageResourcePath final {
    std::filesystem::path package_directory;
    std::string relative_path;
};

std::optional<PackageResourcePath> ResolvePackageResourcePath(
    const PluginServiceContext& context, const abi::StringViewV1 value) {
    const std::string_view raw = ServiceString(value);
    if (raw.empty() || context.package_directory.empty()) return std::nullopt;
    const abc::PluginPackagePathResult relative =
        abc::ValidatePluginPackageRelativePath(raw, false);
    if (!relative.Ok()) return std::nullopt;
    return PackageResourcePath{context.package_directory, Utf8(relative.path)};
}

class ScopedFileHandle final {
public:
    explicit ScopedFileHandle(const HANDLE value) noexcept : value_(value) {}

    ~ScopedFileHandle() {
        if (value_ != INVALID_HANDLE_VALUE) CloseHandle(value_);
    }

    ScopedFileHandle(const ScopedFileHandle&) = delete;
    ScopedFileHandle& operator=(const ScopedFileHandle&) = delete;

    [[nodiscard]] HANDLE Get() const noexcept { return value_; }

private:
    HANDLE value_{INVALID_HANDLE_VALUE};
};

template <typename Request>
abc::UiResourceReadResult ReadPackageResourceBytes(
    const PluginUiServices& ui_services, const Request& request, const std::size_t maximum_bytes,
    const abc::UiResourceAllocationAdmission admission) {
    if (request.package_directory.empty()) {
        return ui_services.read_bytes(
            std::filesystem::path(request.relative_path), maximum_bytes, admission);
    }

    HANDLE raw_file = INVALID_HANDLE_VALUE;
    const abc::PluginPackagePathResult opened = abc::OpenConfinedPluginPackageFile(
        request.package_directory, request.relative_path, false, &raw_file);
    if (!opened.Ok() || raw_file == INVALID_HANDLE_VALUE) {
        abc::UiResourceReadResult failed;
        failed.error = opened.error == abc::PluginPackageError::ReparsePoint
            ? abc::UiResourceDecodeError::ReparsePoint
            : abc::UiResourceDecodeError::PathUnavailable;
        return failed;
    }
    const ScopedFileHandle file(raw_file);
    return ui_services.read_handle(file.Get(), maximum_bytes, admission);
}

std::string_view ServiceString(const abi::StringViewV1 value) noexcept {
    return value.data == nullptr ? std::string_view{} : std::string_view(value.data, value.size);
}

abi::StatusV1 CopyLocalizationString(
    const std::string_view value, char* const destination, std::size_t* const inout_size) noexcept {
    if (inout_size == nullptr) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "localization size is null");
    }
    const std::size_t required = value.size() + 1U;
    if (destination == nullptr) {
        *inout_size = required;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (*inout_size < required) {
        *inout_size = required;
        return StatusV1(
            abi::kSTATUS_V1_BUFFER_TOO_SMALL, "localization destination is too small");
    }
    std::memcpy(destination, value.data(), value.size());
    destination[value.size()] = '\0';
    *inout_size = required;
    return StatusV1(abi::kSTATUS_V1_OK);
}

void ReportLocalizationFallback(
    PluginServiceContext& context, std::string detail) noexcept {
    if (context.localization_locale == abc::Locale::EnUs ||
        context.localization_fallback_logged.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    try {
        context.manager->LogPlugin(
            abi::kCORE_LOG_LEVEL_V1_WARNING,
            "plugin localization fallback: " + std::move(detail),
            context.plugin_id, context.generation);
    } catch (...) {
    }
}

template <typename Callback>
abi::StatusV1 InvokeLocalizationService(void* const user, Callback&& callback) noexcept {
    auto* const context = static_cast<PluginServiceContext*>(user);
    if (!ValidServiceContext(context) || context->localization_catalog == nullptr) {
        return StatusV1(
            abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin localization context is invalid");
    }
    auto lease = AcquireServiceCallback(context);
    if (!lease) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    }
    try {
        return callback(*context);
    } catch (...) {
        return StatusV1(abi::kSTATUS_V1_FAILED, "plugin localization service failed");
    }
}

abi::StatusV1 ABC_CALL LocaleV1(
    void* const user, char* const destination, std::size_t* const inout_size) {
    return InvokeLocalizationService(user, [&](const PluginServiceContext& context) {
        return CopyLocalizationString(
            abc::LocaleName(context.localization_locale), destination, inout_size);
    });
}

abi::StatusV1 ABC_CALL TranslateV1(
    void* const user,
    const abi::StringViewV1 key,
    const abi::StringViewV1 english_fallback,
    const abi::StringViewV1* const arguments,
    const std::size_t argument_count,
    char* const destination,
    std::size_t* const inout_size) {
    if (key.data == nullptr || key.size == 0 || english_fallback.data == nullptr ||
        inout_size == nullptr || argument_count > 8U ||
        (argument_count != 0 && arguments == nullptr)) {
        return StatusV1(
            abi::kSTATUS_V1_INVALID_ARGUMENT, "localization request is invalid");
    }
    std::array<std::string_view, 8> argument_views{};
    for (std::size_t index = 0; index < argument_count; ++index) {
        if (arguments[index].data == nullptr && arguments[index].size != 0) {
            return StatusV1(
                abi::kSTATUS_V1_INVALID_ARGUMENT, "localization argument is invalid");
        }
        argument_views[index] = ServiceString(arguments[index]);
    }
    return InvokeLocalizationService(user, [&](PluginServiceContext& context) {
        const abc::PluginTranslation translation = context.localization_catalog->Translate(
            ServiceString(key), ServiceString(english_fallback),
            std::span<const std::string_view>(argument_views.data(), argument_count));
        if (translation.used_english_fallback) {
            ReportLocalizationFallback(
                context,
                "key=" + std::string(ServiceString(key)) + " reason=" +
                    (translation.argument_mismatch
                        ? "argument-mismatch"
                        : "localized-message-unavailable"));
        }
        return CopyLocalizationString(translation.text, destination, inout_size);
    });
}

void* ABC_CALL AllocateV1(void* user, std::size_t size, std::size_t alignment) {
    const auto* context = static_cast<const PluginServiceContext*>(user);
    auto callback = AcquireServiceCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return nullptr;
    if (size == 0 || alignment == 0 || (alignment & (alignment - 1)) != 0) return nullptr;
    return _aligned_malloc(size, alignment);
}

void* ABC_CALL ReallocateV1(
    void* user, void* memory, std::size_t size, std::size_t alignment) {
    const auto* context = static_cast<const PluginServiceContext*>(user);
    auto callback = AcquireServiceCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return nullptr;
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) return nullptr;
    return _aligned_realloc(memory, size, alignment);
}

void ABC_CALL ReleaseV1(void* user, void* memory, std::size_t) {
    const auto* context = static_cast<const PluginServiceContext*>(user);
    auto callback = AcquireServiceCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    _aligned_free(memory);
}

void ABC_CALL LogV1(void* user, std::uint32_t level, abi::StringViewV1 message) {
    std::string copy = message.data == nullptr ? std::string{} : std::string(message.data, message.size);
    auto* context = static_cast<PluginServiceContext*>(user);
    auto callback = AcquireServiceCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) return;
    if (context != nullptr && context->manager != nullptr && g_manager == context->manager) {
        {
            std::scoped_lock lock(context->log_mutex);
            context->log_activity.Record(MonitorSecond(MonitorClock::now()), 0);
        }
        context->manager->LogPlugin(
            static_cast<abi::CoreLogLevelV1>(level), std::move(copy),
            context->plugin_id, context->generation);
    } else {
        HostLog(static_cast<abi::CoreLogLevelV1>(level), copy.c_str());
    }
}

abi::StatusV1 RequireRawMemoryCapability(
    const PluginServiceContext* context,
    const std::string_view capability) noexcept {
    if (context == nullptr) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    }
    const abc::PluginServiceAuthorization authorization =
        context->capabilities.AuthorizeRawMemory(capability);
    if (authorization.allowed) return StatusV1(abi::kSTATUS_V1_OK);
    return StatusV1(
        abi::kSTATUS_V1_PERMISSION_DENIED,
        capability == "memory-read"
            ? "manifest capability memory-read is required"
            : "manifest capability memory-write is required");
}

abi::StatusV1 ABC_CALL ReadV1(
    void* user, std::uintptr_t address, abi::MutableByteSpanV1 destination) {
    const auto* context = static_cast<const PluginServiceContext*>(user);
    if (!ValidServiceContext(context)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    }
    auto callback = AcquireServiceCallback(context);
    if (!callback) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    }
    const abi::StatusV1 authorization = RequireRawMemoryCapability(context, "memory-read");
    if (authorization.code != abi::kSTATUS_V1_OK) return authorization;
    return destination.data != nullptr && ReadHostMemory(address, destination.data, destination.size)
        ? StatusV1(abi::kSTATUS_V1_OK)
        : StatusV1(abi::kSTATUS_V1_FAILED, "memory read failed");
}

abi::StatusV1 ABC_CALL WriteV1(
    void* user, std::uintptr_t address, abi::ByteSpanV1 source) {
    const auto* context = static_cast<const PluginServiceContext*>(user);
    if (!ValidServiceContext(context)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    }
    auto callback = AcquireServiceCallback(context);
    if (!callback) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    }
    const abi::StatusV1 authorization = RequireRawMemoryCapability(context, "memory-write");
    if (authorization.code != abi::kSTATUS_V1_OK) return authorization;
    return source.data != nullptr && WriteHostMemory(address, source.data, source.size)
        ? StatusV1(abi::kSTATUS_V1_OK)
        : StatusV1(abi::kSTATUS_V1_FAILED, "memory write failed");
}

#if ABC_SDK_HAS_CORE_MEMORY_EXTENSIONS
abi::StatusV1 ABC_CALL PatchMemoryV1(
    void* user, std::uintptr_t address, abi::ByteSpanV1 source) {
    const auto* context = static_cast<const PluginServiceContext*>(user);
    if (!ValidServiceContext(context)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    }
    auto callback = AcquireServiceCallback(context);
    if (!callback) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    }
    const abi::StatusV1 authorization = RequireRawMemoryCapability(context, "memory-write");
    if (authorization.code != abi::kSTATUS_V1_OK) return authorization;
    // PatchMemory changes page protection as needed, then writes, then restores -- the distinction
    // core.h draws between WriteMemory and PatchMemory.
    return source.data != nullptr && abc::mem::PatchMemory(address, source.data, source.size)
        ? StatusV1(abi::kSTATUS_V1_OK)
        : StatusV1(abi::kSTATUS_V1_FAILED, "memory patch failed");
}

/* Base address of a loaded module by name.  core.h documents 0 as the not-loaded result rather
 * than an error status, so this returns a bare uintptr_t and reports nothing through StatusV1. */
uintptr_t ABC_CALL ModuleBaseV1(void* user, abi::StringViewV1 module_name) {
    const auto* context = static_cast<const PluginServiceContext*>(user);
    if (!ValidServiceContext(context)) return 0;
    auto callback = AcquireServiceCallback(context);
    if (!callback) return 0;
    if (module_name.data == nullptr || module_name.size == 0) return 0;
    // WideUtf8 takes a NUL-terminated string, and abi::StringViewV1 does not guarantee one, so
    // the view is materialised first.
    const std::wstring wide = WideUtf8(std::string(module_name.data, module_name.size).c_str());
    if (wide.empty()) return 0;
    // RVA consumers need only the requested image's base, not an inventory of
    // every loaded module and path on the Game thread.
    return reinterpret_cast<std::uintptr_t>(GetModuleHandleW(wide.c_str()));
}
#endif

abi::StatusV1 ABC_CALL PluginDirectoryV1(
    void* user, char* destination, std::size_t* inout_size) {
    const auto* context = static_cast<const PluginServiceContext*>(user);
    auto callback = AcquireServiceCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    }
    if (context == nullptr || inout_size == nullptr || context->package_directory.empty()) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin scope is unavailable");
    }
    const std::string encoded = Utf8(context->package_directory);
    const std::size_t required = encoded.size() + 1;
    if (destination == nullptr) {
        *inout_size = required;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (*inout_size < required) {
        *inout_size = required;
        return StatusV1(abi::kSTATUS_V1_BUFFER_TOO_SMALL, "destination is too small");
    }
    std::memcpy(destination, encoded.c_str(), required);
    *inout_size = required;
    return StatusV1(abi::kSTATUS_V1_OK);
}

abi::StatusV1 ABC_CALL PluginStateDirectoryV1(
    void* user, char* destination, std::size_t* inout_size) {
    if (IsSynchronousStateIoForbidden()) {
        return StatusV1(
            abi::kSTATUS_V1_UNAVAILABLE,
            "plugin state I/O is unavailable from game or render callbacks");
    }
    const auto* context = static_cast<const PluginServiceContext*>(user);
    auto callback = AcquireServiceCallback(context);
    if (context != nullptr && context->scope != nullptr && !callback) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    }
    if (context == nullptr || inout_size == nullptr || context->state_directory.empty()) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin state scope is unavailable");
    }
    std::error_code error;
    std::filesystem::create_directories(context->state_directory, error);
    if (error || !std::filesystem::is_directory(context->state_directory, error) || error) {
        return StatusV1(abi::kSTATUS_V1_FAILED, "plugin state directory is unavailable");
    }
    const std::string encoded = Utf8(context->state_directory);
    const std::size_t required = encoded.size() + 1;
    if (destination == nullptr) {
        *inout_size = required;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (*inout_size < required) {
        *inout_size = required;
        return StatusV1(abi::kSTATUS_V1_BUFFER_TOO_SMALL, "destination is too small");
    }
    std::memcpy(destination, encoded.c_str(), required);
    *inout_size = required;
    return StatusV1(abi::kSTATUS_V1_OK);
}

abi::StatusV1 ABC_CALL RegisterConfigSchemaV1(
    void* user, abi::StringViewV1 schema_id, std::uint32_t schema_version,
    abi::ByteSpanV1 schema_json, abi::GenerationHandleV1* handle) {
    return InvokeStateIoService(user, [&](PluginServiceContext& context) {
        return context.platform->RegisterConfigSchema(
            ScopedPlatformOwner(context), ServiceString(schema_id), schema_version, schema_json, handle);
    });
}

abi::StatusV1 ABC_CALL UnregisterConfigSchemaV1(
    void* user, abi::GenerationHandleV1 handle) {
    return InvokeStateIoService(user, [&](PluginServiceContext& context) {
        return context.platform->UnregisterConfigSchema(ScopedPlatformOwner(context), handle);
    });
}

abi::StatusV1 ABC_CALL ReadConfigV1(
    void* user, abi::StringViewV1 schema_id, std::uint32_t* schema_version,
    abi::MutableByteSpanV1 destination, std::size_t* inout_size) {
    return InvokeStateIoService(user, [&](PluginServiceContext& context) {
        return context.platform->ReadConfig(
            ScopedPlatformOwner(context), ServiceString(schema_id), schema_version, destination, inout_size);
    });
}

abi::StatusV1 ABC_CALL WriteConfigV1(
    void* user, abi::StringViewV1 schema_id, std::uint32_t schema_version,
    abi::ByteSpanV1 document) {
    return InvokeStateIoService(user, [&](PluginServiceContext& context) {
        return context.platform->WriteConfig(
            ScopedPlatformOwner(context), ServiceString(schema_id), schema_version, document);
    });
}

abi::StatusV1 ABC_CALL MigrateConfigV1(
    void* user, abi::StringViewV1 schema_id, abi::ConfigMigrationV1 migration,
    void* migration_user) {
    return InvokeStateIoService(user, [&](PluginServiceContext& context) {
        return context.platform->MigrateConfig(
            ScopedPlatformOwner(context), ServiceString(schema_id), migration, migration_user);
    });
}

abi::StatusV1 ABC_CALL ReadStorageV1(
    void* user, abi::StringViewV1 relative_path, abi::MutableByteSpanV1 destination,
    std::size_t* inout_size) {
    return InvokeStateIoService(user, [&](PluginServiceContext& context) {
        return context.platform->ReadStorage(
            ScopedPlatformOwner(context), ServiceString(relative_path), destination, inout_size);
    });
}

abi::StatusV1 ABC_CALL WriteStorageV1(
    void* user, abi::StringViewV1 relative_path, abi::ByteSpanV1 source) {
    return InvokeStateIoService(user, [&](PluginServiceContext& context) {
        return context.platform->WriteStorage(
            ScopedPlatformOwner(context), ServiceString(relative_path), source);
    });
}

abi::StatusV1 ABC_CALL RemoveStorageV1(
    void* user, abi::StringViewV1 relative_path) {
    return InvokeStateIoService(user, [&](PluginServiceContext& context) {
        return context.platform->RemoveStorage(
            ScopedPlatformOwner(context), ServiceString(relative_path));
    });
}

abi::StatusV1 ABC_CALL RuntimeInfoV1(void* user, abi::RuntimeInfoV1* snapshot) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->RuntimeInfo(ScopedPlatformOwner(context), snapshot);
    });
}

abi::StatusV1 ABC_CALL RuntimeVersionV1(
    void* user, char* destination, std::size_t* inout_size) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        static_cast<void>(context);
        return context.platform->RuntimeVersion(destination, inout_size);
    });
}

abi::StatusV1 ABC_CALL RegisterSelfTestV1(
    void* user, abi::StringViewV1 id, abi::DiagnosticSelfTestV1 callback,
    void* callback_user, abi::GenerationHandleV1* handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->RegisterSelfTest(
            ScopedPlatformOwner(context), ServiceString(id), callback, callback_user, handle);
    });
}

abi::StatusV1 ABC_CALL UnregisterSelfTestV1(
    void* user, abi::GenerationHandleV1 handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->UnregisterSelfTest(ScopedPlatformOwner(context), handle);
    });
}

abi::StatusV1 ABC_CALL RunSelfTestV1(
    void* user, abi::StringViewV1 id, abi::MutableByteSpanV1 destination,
    std::size_t* inout_size) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->RunSelfTest(
            ScopedPlatformOwner(context), ServiceString(id), destination, inout_size);
    });
}

abi::StatusV1 ABC_CALL DiagnosticsSnapshotV1(
    void* user, abi::MutableByteSpanV1 destination, std::size_t* inout_size) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->DiagnosticsSnapshot(
            ScopedPlatformOwner(context), destination, inout_size);
    });
}

abi::StatusV1 ABC_CALL ScheduleV1(
    void* user, std::uint32_t delay_milliseconds, abi::TaskCallbackV1 callback,
    void* callback_user, abi::GenerationHandleV1* handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->Schedule(
            ScopedPlatformOwner(context), delay_milliseconds, callback, callback_user, handle);
    });
}

abi::StatusV1 ABC_CALL CancelTaskV1(
    void* user, abi::GenerationHandleV1 handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->CancelTask(ScopedPlatformOwner(context), handle);
    });
}

template <typename Callback>
abi::StatusV1 InvokeScopedIpc(void* user, Callback&& callback) noexcept {
    auto* context = static_cast<PluginServiceContext*>(user);
    if (!ValidServiceContext(context) || context->ipc == nullptr) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin IPC context is invalid");
    }
    auto lease = AcquireServiceCallback(context);
    if (!lease) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    try { return callback(*context); }
    catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "IPC service failed"); }
}

abi::StatusV1 ABC_CALL RegisterIpcEndpointV1(
    void* user, const abi::IpcEndpointDescriptorV1* descriptor,
    abi::IpcRequestHandlerV1 handler, void* callback_user,
    abi::GenerationHandleV1* endpoint) {
    return InvokeScopedIpc(user, [&](PluginServiceContext& context) {
        return context.ipc->RegisterEndpoint(
            IpcOwner(context), descriptor, handler, callback_user, endpoint);
    });
}

abi::StatusV1 ABC_CALL UnregisterIpcEndpointV1(
    void* user, abi::GenerationHandleV1 endpoint) {
    return InvokeScopedIpc(user, [&](PluginServiceContext& context) {
        return context.ipc->UnregisterEndpoint(IpcOwner(context), endpoint);
    });
}

abi::StatusV1 ABC_CALL InvokeIpcV1(
    void* user, const abi::IpcEndpointSelectorV1* selector,
    abi::ByteSpanV1 request, abi::MutableByteSpanV1 response,
    std::size_t* response_size) {
    return InvokeScopedIpc(user, [&](PluginServiceContext& context) {
        return context.ipc->Invoke(
            IpcOwner(context), CurrentIpcDomain(), selector, request, response, response_size);
    });
}

abi::StatusV1 ABC_CALL InvokeIpcAsyncV1(
    void* user, const abi::IpcEndpointSelectorV1* selector,
    abi::ByteSpanV1 request, abi::IpcCompletionCallbackV1 completion,
    void* completion_user, abi::GenerationHandleV1* pending_call) {
    return InvokeScopedIpc(user, [&](PluginServiceContext& context) {
        return context.ipc->InvokeAsync(
            IpcOwner(context), selector, request, completion, completion_user, pending_call);
    });
}

abi::StatusV1 ABC_CALL CancelIpcV1(
    void* user, abi::GenerationHandleV1 pending_call) {
    return InvokeScopedIpc(user, [&](PluginServiceContext& context) {
        return context.ipc->Cancel(IpcOwner(context), pending_call);
    });
}

abi::StatusV1 ABC_CALL SubscribeIpcV1(
    void* user, const abi::IpcEndpointSelectorV1* selector,
    abi::IpcEventCallbackV1 callback, void* callback_user,
    abi::GenerationHandleV1* subscription) {
    return InvokeScopedIpc(user, [&](PluginServiceContext& context) {
        return context.ipc->Subscribe(
            IpcOwner(context), selector, callback, callback_user, subscription);
    });
}

abi::StatusV1 ABC_CALL UnsubscribeIpcV1(
    void* user, abi::GenerationHandleV1 subscription) {
    return InvokeScopedIpc(user, [&](PluginServiceContext& context) {
        return context.ipc->Unsubscribe(IpcOwner(context), subscription);
    });
}

abi::StatusV1 ABC_CALL PublishIpcV1(
    void* user, abi::GenerationHandleV1 endpoint, abi::ByteSpanV1 event) {
    return InvokeScopedIpc(user, [&](PluginServiceContext& context) {
        return context.ipc->Publish(IpcOwner(context), endpoint, event);
    });
}

const abi::WebSocketServiceV1* QueryWebSocketProvider(const PluginManager& manager) noexcept {
    constexpr auto required = offsetof(abi::WebSocketServiceV1, server_info) +
        sizeof(abi::WebSocketServiceV1::server_info);
    const auto* provider = static_cast<const abi::WebSocketServiceV1*>(
        manager.RawProvider(abi::kWEBSOCKET_SERVICE_V1_ID, abi::kWEBSOCKET_SERVICE_V1_VERSION));
    return provider != nullptr && provider->struct_size >= required &&
        provider->service_version >= abi::kWEBSOCKET_SERVICE_V1_VERSION &&
        provider->publish_text && provider->server_info ? provider : nullptr;
}

abi::StatusV1 ABC_CALL PublishWebSocketTextV1(void* user, abi::StringViewV1 message) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        const auto* provider = QueryWebSocketProvider(*context.manager);
        return provider ? provider->publish_text(provider->user, message)
                        : StatusV1(abi::kSTATUS_V1_UNAVAILABLE);
    });
}

abi::StatusV1 ABC_CALL WebSocketInfoV1(void* user, abi::WebSocketServerInfoV1* info) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        const auto* provider = QueryWebSocketProvider(*context.manager);
        return provider ? provider->server_info(provider->user, info)
                        : StatusV1(abi::kSTATUS_V1_UNAVAILABLE);
    });
}

abi::StatusV1 ABC_CALL SetWebSocketPortV1(void* user, std::uint16_t port) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        constexpr auto required = offsetof(abi::WebSocketServiceV1, set_port) +
            sizeof(abi::WebSocketServiceV1::set_port);
        const auto* provider = QueryWebSocketProvider(*context.manager);
        return provider && provider->struct_size >= required && provider->set_port
            ? provider->set_port(provider->user, port) : StatusV1(abi::kSTATUS_V1_UNAVAILABLE);
    });
}

abc::WebServer* QueryWebProvider() noexcept {
    const auto* provider = static_cast<const abc::WebProviderV1*>(
        g_manager ? g_manager->RawProvider(abc::kWebProviderId, 1) : nullptr);
    return provider != nullptr && provider->struct_size >= sizeof(*provider) && provider->service_version == 1
        ? provider->user : nullptr;
}

abi::StatusV1 ABC_CALL InvokeWebRequestV1(
    void* user, const abi::WebRequestV1* request,
    abi::WebResponseV1* response) noexcept {
    auto* binding = static_cast<WebCallbackBinding*>(user);
    if (binding == nullptr || binding->callback == nullptr) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE);
    }
    const ScopedLogThreadDomain domain(abc::LogThreadDomain::Worker);
    ScopedPluginCallback callback_scope(binding->scope, binding->generation, false);
    try {
        return binding->callback(binding->callback_user, request, response);
    } catch (...) {
        return StatusV1(abi::kSTATUS_V1_FAILED, "loopback web callback failed");
    }
}

abi::StatusV1 ABC_CALL RegisterWebV1(
    void* user, abi::StringViewV1 assets, abi::WebCallbackV1 callback,
    void* callback_user, abi::GenerationHandleV1* application) {
    if (application == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT);
    *application = {};
    return InvokeStateIoService(user, [&](PluginServiceContext& context) {
        if (!IsLifecycleOrWorkerCallback(context))
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "web registration requires Lifecycle or Worker");
        auto* provider = QueryWebProvider();
        if (provider == nullptr) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE);
        if (callback == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT);
        auto binding = std::make_shared<WebCallbackBinding>();
        binding->scope = context.scope;
        binding->generation = context.generation;
        binding->callback = callback;
        binding->callback_user = callback_user;
        return provider->Register(context.scope, context.profile_package_directory,
            ServiceString(assets), InvokeWebRequestV1, binding.get(), application, binding);
    });
}

abi::StatusV1 ABC_CALL UnregisterWebV1(
    void* user, abi::GenerationHandleV1 application) {
    return InvokeStateIoService(user, [&](PluginServiceContext& context) {
        if (!IsLifecycleOrWorkerCallback(context))
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "web removal requires Lifecycle or Worker");
        auto* provider = QueryWebProvider();
        return provider == nullptr ? StatusV1(abi::kSTATUS_V1_UNAVAILABLE)
            : provider->Unregister(context.scope, application);
    });
}

abi::StatusV1 ABC_CALL WebUrlV1(
    void* user, abi::GenerationHandleV1 application, char* destination, std::size_t* inout_size) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        auto* provider = QueryWebProvider();
        return provider == nullptr ? StatusV1(abi::kSTATUS_V1_UNAVAILABLE)
            : provider->Url(context.scope, application, destination, inout_size);
    });
}

abi::StatusV1 ABC_CALL RegisterGameStopCleanupV1(
    void* user, abi::GameStopCleanupV1 callback, void* callback_user,
    abi::GenerationHandleV1* handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->RegisterGameStopCleanup(
            ScopedPlatformOwner(context), callback, callback_user, handle);
    });
}

abi::StatusV1 ABC_CALL UnregisterGameStopCleanupV1(
    void* user, abi::GenerationHandleV1 handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->UnregisterGameStopCleanup(ScopedPlatformOwner(context), handle);
    });
}

abi::StatusV1 ABC_CALL RegisterCommandV1(
    void* user, abi::StringViewV1 name, abi::StringViewV1 description,
    abi::CommandCallbackV1 callback, void* callback_user, abi::GenerationHandleV1* handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->RegisterCommand(
            ScopedPlatformOwner(context), ServiceString(name), ServiceString(description),
            callback, callback_user, handle);
    });
}

abi::StatusV1 ABC_CALL UnregisterCommandV1(
    void* user, abi::GenerationHandleV1 handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->UnregisterCommand(ScopedPlatformOwner(context), handle);
    });
}

abi::StatusV1 ABC_CALL InvokeCommandV1(
    void* user, abi::StringViewV1 name, abi::StringViewV1 arguments,
    abi::MutableByteSpanV1 destination, std::size_t* inout_size) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->InvokeCommand(
            ScopedPlatformOwner(context), ServiceString(name), ServiceString(arguments),
            destination, inout_size);
    });
}

abi::StatusV1 ABC_CALL PostNotificationV1(
    void* user, abi::NotificationSeverityV1 severity, abi::StringViewV1 title,
    abi::StringViewV1 body, std::uint32_t timeout_milliseconds,
    abi::GenerationHandleV1* handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->PostNotification(
            ScopedPlatformOwner(context), severity, ServiceString(title), ServiceString(body),
            timeout_milliseconds, handle);
    });
}

abi::StatusV1 ABC_CALL DismissNotificationV1(
    void* user, abi::GenerationHandleV1 handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->DismissNotification(ScopedPlatformOwner(context), handle);
    });
}

abi::StatusV1 ABC_CALL ResolveSignatureV1(
    void* user, abi::StringViewV1 module_name, abi::StringViewV1 section_name,
    abi::StringViewV1 pattern, std::uintptr_t* address) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->ResolveSignature(
            ScopedPlatformOwner(context), ServiceString(module_name), ServiceString(section_name),
            ServiceString(pattern), address, !IsSynchronousStateIoForbidden());
    });
}

abi::StatusV1 ABC_CALL ResolveSignatureLayoutV2(
    void* user, const abi::SignatureLayoutRequestV2* request,
    std::uintptr_t* addresses, const std::uint32_t address_count,
    std::uint32_t* offsets, const std::uint32_t offset_count) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->ResolveSignatureLayout(
            ScopedPlatformOwner(context), request, addresses, address_count, offsets, offset_count,
            !IsSynchronousStateIoForbidden());
    });
}

abi::StatusV1 ABC_CALL ResolveSignaturesV3(
    void* user, abi::StringViewV1 module_name, abi::StringViewV1 section_name,
    const abi::StringViewV1* patterns, std::uint32_t count,
    std::uint32_t* status_codes, std::uintptr_t* addresses) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->ResolveSignatures(
            ScopedPlatformOwner(context), ServiceString(module_name), ServiceString(section_name),
            patterns, count, status_codes, addresses, !IsSynchronousStateIoForbidden());
    });
}

abi::StatusV1 ABC_CALL CreateHookV1(
    void* user, const abi::HookRequestV1* request, std::uintptr_t* original,
    abi::GenerationHandleV1* handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->CreateHook(ScopedPlatformOwner(context), request, original, handle);
    });
}

abi::StatusV1 ABC_CALL ReleaseHookV1(
    void* user, abi::GenerationHandleV1 handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->ReleaseHook(ScopedPlatformOwner(context), handle);
    });
}

abi::StatusV1 ABC_CALL CreateHookV2(
    void* user, const abi::HookSpecV2* spec, abi::HookInfoV2* info) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        if (spec && spec->struct_size >= sizeof(*spec) && spec->kind == abi::kHOOK_V2_SIGNATURE) {
            if (!context.capabilities.HasCapability("interop-signature"))
                return StatusV1(abi::kSTATUS_V1_PERMISSION_DENIED, "signature hook capability is not granted");
            if (!IsLifecycleOrWorkerCallback(context))
                return StatusV1(abi::kSTATUS_V1_PERMISSION_DENIED, "signature hooks require Lifecycle or Worker");
        }
        return context.platform->CreateHookV2(ScopedPlatformOwner(context), spec, info);
    });
}

abi::StatusV1 ABC_CALL EnableHookV2(void* user, abi::GenerationHandleV1 handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->EnableHook(ScopedPlatformOwner(context), handle);
    });
}

abi::StatusV1 ABC_CALL DisableHookV2(void* user, abi::GenerationHandleV1 handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->DisableHook(ScopedPlatformOwner(context), handle);
    });
}

abi::StatusV1 ABC_CALL HookStateV2(
    void* user, abi::GenerationHandleV1 handle, abi::HookStateV2* state) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->HookState(ScopedPlatformOwner(context), handle, state);
    });
}

abi::StatusV1 ABC_CALL ReadHookOriginalBytesV2(
    void* user, uintptr_t address, abi::MutableByteSpanV1 destination) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        const auto granted = RequireRawMemoryCapability(&context, "memory-read");
        if (granted.code != abi::kSTATUS_V1_OK) return granted;
        return context.platform->ReadOriginalBytes(address, destination);
    });
}

abi::StatusV1 ABC_CALL BeginHookCallbackV1(
    void* user, abi::GenerationHandleV1 hook, abi::GenerationHandleV1* callback_lease) {
    auto* context = static_cast<PluginServiceContext*>(user);
    if (!ValidServiceContext(context) || !context->platform)
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    try { return context->platform->BeginHookCallback(context->scope.get(), hook, callback_lease); }
    catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "hook callback entry failed"); }
}

abi::StatusV1 ABC_CALL EndHookCallbackV1(
    void* user, abi::GenerationHandleV1 callback_lease) {
    auto* context = static_cast<PluginServiceContext*>(user);
    if (!ValidServiceContext(context) || !context->platform)
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    try { return context->platform->EndHookCallback(context->scope.get(), callback_lease); }
    catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "hook callback lease release failed"); }
}

abi::StatusV1 ABC_CALL ApplyPatchV1(
    void* user, std::uintptr_t address, abi::ByteSpanV1 replacement,
    abi::StringViewV1 label, abi::GenerationHandleV1* handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->ApplyPatch(
            ScopedPlatformOwner(context), address, replacement, ServiceString(label), handle);
    });
}

abi::StatusV1 ABC_CALL ReleasePatchV1(
    void* user, abi::GenerationHandleV1 handle) {
    return InvokeScopedPlatform(user, [&](PluginServiceContext& context) {
        return context.platform->ReleasePatch(ScopedPlatformOwner(context), handle);
    });
}

abi::StatusV1 ABC_CALL RegisterWindowV1(
    void* user, const abi::WindowSpecV1* spec, abi::GenerationHandleV1* handle) {
    if (handle == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "window handle is null");
    *handle = {};
    if (spec == nullptr || spec->struct_size < sizeof(*spec)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "window spec is invalid");
    }
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        abc::UiWindowRequest request;
        request.id = std::string(ServiceString(spec->id));
        request.title = std::string(ServiceString(spec->title));
        request.flags = spec->flags;
        request.persist_settings = (spec->flags & abi::kWINDOW_V1_NO_SAVED_SETTINGS) == 0;
        request.initial_width = spec->initial_width;
        request.initial_height = spec->initial_height;
        request.constraints = {
            spec->minimum_width, spec->minimum_height, spec->maximum_width, spec->maximum_height};
        request.default_open = spec->default_open != 0;
        const auto resource = context.ui_resources->RegisterWindow(context.scope, std::move(request));
        if (!resource) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "window spec was rejected");
        *handle = GenerationHandle(context, resource);
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL ReleaseWindowV1(
    void* user, const abi::GenerationHandleV1 handle) {
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!ReleaseUiResource(context, handle, abc::UiResourceKind::Window)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "window handle is not live");
        }
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL SetWindowOpenV1(
    void* user, const abi::GenerationHandleV1 handle, const std::int32_t open) {
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!ValidGenerationHandle(context, handle) ||
            !(open == 0
                ? context.ui_resources->CloseWindow(context.scope, UiHandle(handle))
                : context.ui_resources->OpenWindow(context.scope, UiHandle(handle)))) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "window handle is not live");
        }
        // Only an explicit request from this generation's persistent HUD
        // may open its single report while the rest of the UI stays hidden.
        if (IsActiveDrawResourceCallback(context) && context.ui_proxy_context &&
            context.capabilities.HasCapability("ui-overlay-persistent") &&
            context.ui_resources->WindowGroupState(context.scope).window_count == 1) {
            auto& proxy = *context.ui_proxy_context;
            proxy.focus_next = open ? UiHandle(handle) : abc::UiResourceHandle{};
            if (proxy.persistent_only) proxy.presented = proxy.focus_next;
        }
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL ToggleWindowV1(
    void* user, const abi::GenerationHandleV1 handle) {
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!ValidGenerationHandle(context, handle) ||
            !context.ui_resources->ToggleWindow(context.scope, UiHandle(handle))) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "window handle is not live");
        }
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL WindowStateV1(
    void* user, const abi::GenerationHandleV1 handle, abi::WindowStateV1* state) {
    if (state == nullptr || state->struct_size < sizeof(*state)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "window state is invalid");
    }
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!ValidGenerationHandle(context, handle)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "window handle is not live");
        }
        const auto window = context.ui_resources->WindowState(context.scope, UiHandle(handle));
        if (!window) return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "window handle is not live");
        *state = {sizeof(*state), window->flags, window->width, window->height,
            context.ui_resources->DeviceGeneration(), window->open ? 1 : 0, 0};
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL BeginWindowV1(
    void* user, const abi::GenerationHandleV1 handle, const std::uint32_t flags,
    std::int32_t* visible) {
    if (visible == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "visible is null");
    *visible = 0;
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!IsActiveDrawResourceCallback(context)) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "window rendering is not active");
        }
        if (!ValidGenerationHandle(context, handle)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "window handle is not live");
        }
        const auto window = context.ui_resources->WindowState(context.scope, UiHandle(handle));
        if (!window) return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "window handle is not live");
        if (!window->open) return StatusV1(abi::kSTATUS_V1_OK);
        if (context.ui_proxy_context == nullptr || context.ui_stack == nullptr ||
            context.ui_proxy_context->service == nullptr ||
            context.ui_proxy_context->service->begin_window == nullptr) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "window stack is not ready");
        }
        const abi::UiServiceV1* ui = context.ui;
        if (ui == nullptr || ui->set_next_window_size == nullptr || ui->begin_window == nullptr) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "window rendering is not active");
        }
        if (HasUiField<decltype(abi::UiServiceV1::set_next_window_size_constraints)>(
                ui, offsetof(abi::UiServiceV1, set_next_window_size_constraints)) &&
            ui->set_next_window_size_constraints != nullptr) {
            ui->set_next_window_size_constraints(
                ui->user, window->constraints.minimum_width,
                window->constraints.minimum_height, window->constraints.maximum_width,
                window->constraints.maximum_height);
        }
        if (window->width > 0.0F && window->height > 0.0F) {
            ui->set_next_window_size(ui->user, window->width, window->height, kHostWindowFirstUse);
        }
        const std::string title = window->title + "###" + window->stable_id;
        // Reserve before acquiring the host UI stack. Once begin_window succeeds,
        // recording the matching end must not allocate and fail independently.
        if (context.open_windows.size() == context.open_windows.max_size()) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "window stack is exhausted");
        }
        context.open_windows.reserve(context.open_windows.size() + 1U);
        int open = 1;
        const std::size_t stack_size = context.ui_stack->entries.size();
        int result{};
        {
            ScopedUiProxyWindowKind scoped_kind(
                *context.ui_proxy_context, UiStackEntryKind::ScopedWindow, UiHandle(handle));
            auto& proxy = *context.ui_proxy_context;
            auto host_flags = ToHostUiWindowFlags(window->flags | flags);
            if (!proxy.overlay_only && proxy.focus_next == UiHandle(handle)) {
                host_flags |= abc::kPresentHostWindow;
                proxy.focus_next = {};
            }
            result = ui->begin_window(ui->user, {title.data(), title.size()}, &open, host_flags);
        }
        if (context.ui_stack->entries.size() != stack_size + 1U ||
            !context.ui_stack->HasTop(UiStackEntryKind::ScopedWindow, UiHandle(handle))) {
            context.ui_stack->MarkMismatch();
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "window stack is unavailable");
        }
        if (open == 0) static_cast<void>(context.ui_resources->CloseWindow(context.scope, UiHandle(handle)));
        context.open_windows.push_back(UiHandle(handle));
        *visible = result != 0 ? 1 : 0;
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL EndWindowV1(
    void* user, const abi::GenerationHandleV1 handle) {
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!IsActiveDrawResourceCallback(context)) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "window rendering is not active");
        }
        if (!ValidGenerationHandle(context, handle) || context.open_windows.empty() ||
            context.open_windows.back() != UiHandle(handle)) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "window end is unbalanced");
        }
        if (context.ui_proxy_context == nullptr || context.ui_stack == nullptr ||
            context.ui_proxy_context->service == nullptr ||
            context.ui_proxy_context->service->end_window == nullptr ||
            !context.ui_stack->HasTop(UiStackEntryKind::ScopedWindow, UiHandle(handle))) {
            if (context.ui_stack != nullptr) context.ui_stack->MarkMismatch();
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "window end is unbalanced");
        }
        const abi::UiServiceV1* ui = context.ui;
        if (ui == nullptr || ui->end_window == nullptr) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "window rendering is not active");
        }
        if (!context.ui_proxy_context->overlay_only &&
            HasUiField<decltype(abi::UiServiceV1::get_window_size)>(
                ui, offsetof(abi::UiServiceV1, get_window_size)) &&
            ui->get_window_size != nullptr) {
            float width{};
            float height{};
            ui->get_window_size(ui->user, &width, &height);
            static_cast<void>(context.ui_resources->SetWindowSize(
                context.scope, UiHandle(handle), width, height));
        }
        {
            ScopedUiProxyWindowKind scoped_kind(
                *context.ui_proxy_context, UiStackEntryKind::ScopedWindow, UiHandle(handle));
            ui->end_window(ui->user);
        }
        context.open_windows.pop_back();
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL RequestFontV1(
    void* user, const abi::FontRequestV1* request, abi::GenerationHandleV1* handle) {
    if (handle == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "font handle is null");
    *handle = {};
    if (request == nullptr || request->struct_size < sizeof(*request)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "font request is invalid");
    }
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        const auto path = ResolvePackageResourcePath(context, request->relative_path);
        if (!path) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "font path escapes package");
        abc::UiFontRequest descriptor;
        descriptor.package_directory = path->package_directory;
        descriptor.relative_path = path->relative_path;
        descriptor.flags = request->flags;
        descriptor.size_pixels = request->size_pixels;
        descriptor.glyph_range = static_cast<abc::UiGlyphRange>(request->glyph_range);
        const auto resource = context.ui_resources->RequestFont(context.scope, std::move(descriptor));
        if (!resource) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "font request was rejected");
        if (!context.manager->QueueUiFontLoad(context.scope, resource)) {
            static_cast<void>(context.ui_resources->Release(context.scope, resource));
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "font worker is not available");
        }
        *handle = GenerationHandle(context, resource);
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL ReleaseFontV1(
    void* user, const abi::GenerationHandleV1 handle) {
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!ReleaseUiResource(context, handle, abc::UiResourceKind::Font)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "font handle is not live");
        }
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

std::uint32_t ToFontStateFlags(const abc::UiResourceState state) noexcept {
    switch (state) {
    case abc::UiResourceState::Queued: return abi::kFONT_STATE_V1_QUEUED;
    case abc::UiResourceState::Ready: return abi::kFONT_STATE_V1_READY;
    case abc::UiResourceState::Failed: return abi::kFONT_STATE_V1_FAILED;
    case abc::UiResourceState::StaleDevice: return abi::kFONT_STATE_V1_STALE_DEVICE;
    default: return abi::kFONT_STATE_V1_NONE;
    }
}

abi::StatusV1 ABC_CALL FontStateV1(
    void* user, const abi::GenerationHandleV1 handle, abi::FontStateV1* state) {
    if (state == nullptr || state->struct_size < sizeof(*state)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "font state is invalid");
    }
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        const auto font = FindUiResource(context, handle, abc::UiResourceKind::Font);
        if (!font) return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "font handle is not live");
        *state = {sizeof(*state), ToFontStateFlags(font->state), font->effective_font_size_pixels,
            font->font_scale, font->device_generation,
            font->state == abc::UiResourceState::Ready ? 1 : 0, 0};
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL PushFontV1(
    void* user, const abi::GenerationHandleV1 handle) {
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!IsActiveDrawResourceCallback(context)) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "font rendering is not active");
        }
        const auto font = FindUiResource(context, handle, abc::UiResourceKind::Font);
        if (!font) return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "font handle is not live");
        if (font->state == abc::UiResourceState::Failed) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "font atlas build failed");
        }
        if (context.ui_stack == nullptr || !context.ui_stack->ReserveNext()) {
            if (context.ui_stack != nullptr) context.ui_stack->MarkMismatch();
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "font stack is exhausted");
        }
        // Match BeginWindowV1: grow bookkeeping before the backend changes its
        // font stack so a later allocation failure cannot leave it unbalanced.
        if (context.pushed_fonts.size() == context.pushed_fonts.max_size()) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "font stack is exhausted");
        }
        context.pushed_fonts.reserve(context.pushed_fonts.size() + 1U);
        if (!context.manager->PushUiFont(context.scope, UiHandle(handle))) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "font render backend is not ready");
        }
        context.ui_stack->PushReserved({UiStackEntryKind::Font, UiHandle(handle)});
        context.pushed_fonts.push_back(UiHandle(handle));
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL PopFontV1(void* user) {
    return InvokeUiResourceService(user, [](PluginServiceContext& context) {
        if (!IsActiveDrawResourceCallback(context)) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "font rendering is not active");
        }
        if (context.pushed_fonts.empty() || context.ui_stack == nullptr ||
            !context.ui_stack->HasTop(UiStackEntryKind::Font, context.pushed_fonts.back())) {
            if (context.ui_stack != nullptr) context.ui_stack->MarkMismatch();
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "font pop is unbalanced");
        }
        if (!context.manager->PopUiFont()) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "font render backend is not ready");
        }
        static_cast<void>(context.ui_stack->Consume(
            UiStackEntryKind::Font, context.pushed_fonts.back()));
        context.pushed_fonts.pop_back();
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL RequestTextureV1(
    void* user, const abi::TextureRequestV1* request, abi::GenerationHandleV1* handle) {
    if (handle == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "texture handle is null");
    *handle = {};
    if (request == nullptr || request->struct_size < sizeof(*request) ||
        (request->encoded_bytes.size != 0 && request->encoded_bytes.data == nullptr)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "texture request is invalid");
    }
    if (request->format == abi::kTEXTURE_FORMAT_V1_RGBA8) {
        if (request->encoded_bytes.size > abc::kDefaultUiResourceDecodedByteLimit) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "raw RGBA texture exceeds byte limit");
        }
    } else if (request->encoded_bytes.size > abc::kDefaultUiResourceEncodedByteLimit) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "encoded texture exceeds byte limit");
    }
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        abc::UiTextureRequest descriptor;
        if (request->relative_path.size != 0) {
            const auto path = ResolvePackageResourcePath(context, request->relative_path);
            if (!path) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "texture path escapes package");
            descriptor.package_directory = path->package_directory;
            descriptor.relative_path = path->relative_path;
        }
        descriptor.flags = request->flags;
        descriptor.format = static_cast<abc::UiTextureFormat>(request->format);
        descriptor.width = request->width;
        descriptor.height = request->height;
        if (descriptor.format == abc::UiTextureFormat::Rgba8) {
            constexpr std::uint64_t bytes_per_pixel = 4U;
            const std::uint64_t maximum_bytes = abc::kDefaultUiResourceDecodedByteLimit;
            if (request->width == 0 || request->height == 0 ||
                request->width > abc::kDefaultUiResourceImageDimensionLimit ||
                request->height > abc::kDefaultUiResourceImageDimensionLimit ||
                static_cast<std::uint64_t>(request->width) >
                    maximum_bytes / bytes_per_pixel / request->height) {
                return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "raw RGBA texture dimensions are invalid");
            }
            const std::uint64_t expected = static_cast<std::uint64_t>(request->width) *
                static_cast<std::uint64_t>(request->height) * bytes_per_pixel;
            if (expected != request->encoded_bytes.size) {
                return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "raw RGBA texture dimensions are invalid");
            }
        } else if (request->width != 0 || request->height != 0) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "encoded texture dimensions must be zero");
        }

        const abc::UiResourceStagingReservation reservation =
            context.ui_resources->ReserveStaging(request->encoded_bytes.size);
        if (request->encoded_bytes.size != 0 && !reservation) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "texture staging budget is exhausted");
        }

        abc::UiResourceHandle resource;
        try {
            if (request->encoded_bytes.size != 0) {
                descriptor.encoded_bytes.assign(
                    request->encoded_bytes.data,
                    request->encoded_bytes.data + request->encoded_bytes.size);
            }
            resource = context.ui_resources->RequestTexture(
                context.scope, std::move(descriptor), reservation);
        } catch (...) {
            static_cast<void>(context.ui_resources->ReleaseStaging(reservation));
            throw;
        }
        static_cast<void>(context.ui_resources->ReleaseStaging(reservation));
        if (!resource) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "texture request was rejected");
        if (!context.manager->QueueUiTextureLoad(context.scope, resource)) {
            static_cast<void>(context.ui_resources->Release(context.scope, resource));
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "texture worker is not available");
        }
        *handle = GenerationHandle(context, resource);
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

#if ABC_SDK_HAS_GPU_TEXTURE
abi::StatusV1 ABC_CALL RequestSharedGpuTextureV1(
    void* user, const std::uint64_t shared_nt_handle, const std::uint32_t width,
    const std::uint32_t height, const std::uint32_t flags, abi::GenerationHandleV1* handle) {
    if (handle == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "texture handle is null");
    *handle = {};
    if (shared_nt_handle == 0 || shared_nt_handle == UINT64_MAX || width == 0 || height == 0 ||
        width > abc::kDefaultUiResourceImageDimensionLimit ||
        height > abc::kDefaultUiResourceImageDimensionLimit ||
        (flags & ~(abi::kGPU_TEXTURE_V1_FORCE_OPAQUE|abi::kGPU_TEXTURE_V1_ALL_SHADER_STAGES)) != 0 ||
        static_cast<std::uint64_t>(width) * height * 4U > abc::kDefaultUiResourceDecodedByteLimit) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "shared GPU texture request is invalid");
    }
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        HANDLE duplicate{};
        if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(shared_nt_handle),
                GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "shared GPU texture handle is invalid");
        }
        abc::UiTextureRequest request;
        request.shared_d3d12_handle = std::shared_ptr<void>(duplicate, [](void* value) { CloseHandle(value); });
        request.format = abc::UiTextureFormat::SharedD3D12;
        request.width = width; request.height = height; request.flags = flags;
        const std::array<std::uint64_t,2> identity{
            reinterpret_cast<std::uint64_t>(duplicate),
            context.next_gpu_texture_identity.fetch_add(1,std::memory_order_relaxed)};
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(identity.data());
        request.encoded_bytes.assign(bytes,bytes+sizeof(identity));
        const auto resource = context.ui_resources->RequestTexture(context.scope,std::move(request));
        if (!resource) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "shared GPU texture request was rejected");
        *handle = GenerationHandle(context,resource);
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL ReadGpuTextureV1(void* user,
    abi::GenerationHandleV1 handle,abi::MutableByteSpanV1 destination,
    std::uint32_t* width,std::uint32_t* height) {
    if (!width || !height) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT);
    *width = *height = 0;
    return InvokeUiResourceService(user,[&](PluginServiceContext& context) {
        auto domain = g_log_thread_domain.Get();
        if (domain == abc::LogThreadDomain::Unknown && context.platform->IsWorkerThread()) domain = abc::LogThreadDomain::Worker;
        if (domain != abc::LogThreadDomain::Worker) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE,"texture readback requires Worker");
        if (!ValidGenerationHandle(context,handle)) return StatusV1(abi::kSTATUS_V1_NOT_FOUND);
        const auto texture = context.ui_resources->ResourceState(context.scope,UiHandle(handle));
        if (!texture || texture->kind != abc::UiResourceKind::Texture || !texture->texture_width || !texture->texture_height ||
            texture->texture_width > 4096 || texture->texture_height > 4096) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT);
        *width = texture->texture_width; *height = texture->texture_height;
        const auto size = static_cast<std::size_t>(*width)* *height*4;
        if (!destination.data || destination.size < size) return StatusV1(abi::kSTATUS_V1_BUFFER_TOO_SMALL);
        return context.manager->ReadUiTexture(context.scope,UiHandle(handle),{destination.data,size}) ?
            StatusV1(abi::kSTATUS_V1_OK) : StatusV1(abi::kSTATUS_V1_UNAVAILABLE,"texture readback failed or was cancelled");
    });
}

#endif
abi::StatusV1 ABC_CALL ReleaseTextureV1(
    void* user, const abi::GenerationHandleV1 handle) {
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!ReleaseUiResource(context, handle, abc::UiResourceKind::Texture)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "texture handle is not live");
        }
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

std::uint32_t ToTextureStateFlags(const abc::UiResourceState state) noexcept {
    switch (state) {
    case abc::UiResourceState::Queued: return abi::kTEXTURE_STATE_V1_QUEUED;
    case abc::UiResourceState::Ready: return abi::kTEXTURE_STATE_V1_READY;
    case abc::UiResourceState::Failed: return abi::kTEXTURE_STATE_V1_FAILED;
    case abc::UiResourceState::StaleDevice: return abi::kTEXTURE_STATE_V1_STALE_DEVICE;
    default: return abi::kTEXTURE_STATE_V1_NONE;
    }
}

abi::StatusV1 ABC_CALL TextureStateV1(
    void* user, const abi::GenerationHandleV1 handle, abi::TextureStateV1* state) {
    if (state == nullptr || state->struct_size < sizeof(*state)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "texture state is invalid");
    }
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        const auto texture = FindUiResource(context, handle, abc::UiResourceKind::Texture);
        if (!texture) return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "texture handle is not live");
        *state = {sizeof(*state), ToTextureStateFlags(texture->state), texture->texture_width,
            texture->texture_height, texture->device_generation, texture->staged_bytes};
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL DrawTextureV1(
    void* user, const abi::GenerationHandleV1 handle, const float width, const float height,
    std::uint32_t tint_rgba) {
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!IsActiveDrawResourceCallback(context)) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "texture rendering is not active");
        }
        const auto texture = FindUiResource(context, handle, abc::UiResourceKind::Texture);
        if (!texture) return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "texture handle is not live");
        if (texture->state == abc::UiResourceState::Failed) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "texture decode or upload failed");
        }
        if (!context.manager->DrawUiTexture(
                context.scope, UiHandle(handle), width, height, tint_rgba)) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "texture render backend is not ready");
        }
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL DrawTextureOverlayV1(
    void* user, const abi::GenerationHandleV1 handle, const float x, const float y,
    const float width, const float height, const std::uint32_t tint_rgba) {
    if (!std::isfinite(x) || !std::isfinite(y)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "texture position is invalid");
    }
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!IsActiveDrawResourceCallback(context)) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "texture rendering is not active");
        }
        const auto texture = FindUiResource(context, handle, abc::UiResourceKind::Texture);
        if (!texture) return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "texture handle is not live");
        if (texture->state == abc::UiResourceState::Failed) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "texture decode or upload failed");
        }
        abc::UiTextureDrawRequest request;
        request.x = x;
        request.y = y;
        request.width = width;
        request.height = height;
        request.tint_rgba = tint_rgba;
        request.on_top = true;
        request.viewport_relative = true;
        if (!context.manager->DrawUiTextureEx(context.scope, UiHandle(handle), request)) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "texture render backend is not ready");
        }
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL InputSnapshotV1(void* user, abi::InputSnapshotV1* snapshot) {
    if (snapshot == nullptr || snapshot->struct_size < sizeof(*snapshot)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "input snapshot is invalid");
    }
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (context.input == nullptr) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "input is not ready");
        PopulateInputSnapshot(context.input->Snapshot(), *snapshot);
        if (const auto capture = context.input->UiCapture()) {
            snapshot->capture_flags = ToInputCaptureFlags(capture->state.flags);
        }
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL WasPressedV1(
    void* user, const std::uint32_t virtual_key, std::int32_t* pressed) {
    if (pressed == nullptr || virtual_key == 0 || virtual_key >= abc::kInputKeyCount) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "input key is invalid");
    }
    *pressed = 0;
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (context.input == nullptr) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "input is not ready");
        *pressed = context.input->WasPressed(
            abc::InputControl::ForKey(static_cast<abc::InputKey>(virtual_key))) ? 1 : 0;
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

#if ABC_SDK_HAS_MCP && ABC_ENABLE_MCP
template<class Callback> abi::StatusV1 InvokeMcpService(void* user,Callback&& callback) noexcept {
    auto* context = static_cast<PluginServiceContext*>(user);
    if (!ValidServiceContext(context)) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT,"plugin MCP context is invalid");
    auto lease = AcquireServiceCallback(context);
    if (!lease) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE,"plugin scope is stopping");
    try { return callback(*context); } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED,"MCP service failed"); }
}
abi::StatusV1 ABC_CALL RegisterMcpToolV1(void* user,const abi::McpToolSpecV1* spec,abi::McpToolCallbackV1 callback,void* callback_user,abi::GenerationHandleV1* handle) {
    if (!spec || !callback || !handle) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT,"MCP tool arguments are invalid");
    return InvokeMcpService(user,[&](PluginServiceContext& context) {
        if (!context.mcp) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE,"MCP is unavailable");
        const auto scope = context.scope; const auto generation = context.generation;
        return context.mcp->Register(scope,*spec,[scope,generation,callback,callback_user](abi::GenerationHandleV1 request,std::string_view args) {
            ScopedPluginCallback activation(scope,generation,false); callback(callback_user,request,{args.data(),args.size()});
        },handle);
    });
}
abi::StatusV1 ABC_CALL ReleaseMcpToolV1(void* user,abi::GenerationHandleV1 handle) {
    return InvokeMcpService(user,[&](PluginServiceContext& context) { return context.mcp ? context.mcp->Release(context.scope,handle) : StatusV1(abi::kSTATUS_V1_UNAVAILABLE,"MCP is unavailable"); });
}
abi::StatusV1 ABC_CALL CompleteMcpToolV1(void* user,abi::GenerationHandleV1 request,abi::StringViewV1 result) {
    return InvokeMcpService(user,[&](PluginServiceContext& context) { return context.mcp ? context.mcp->Complete(context.scope,request,ServiceString(result)) : StatusV1(abi::kSTATUS_V1_UNAVAILABLE,"MCP is unavailable"); });
}
abi::StatusV1 ABC_CALL McpRequestActiveV1(void* user,abi::GenerationHandleV1 request,std::int32_t* active) {
    if (!active) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT,"MCP request state output is null");
    *active = 0;
    return InvokeMcpService(user,[&](PluginServiceContext& context) { return context.mcp ? context.mcp->RequestActive(context.scope,request,active) : StatusV1(abi::kSTATUS_V1_UNAVAILABLE,"MCP is unavailable"); });
}
#endif
abi::StatusV1 ABC_CALL RegisterHotkeyV1(
    void* user, const abi::HotkeySpecV1* spec, abi::HotkeyCallbackV1 callback,
    void* callback_user, abi::GenerationHandleV1* handle) {
    if (handle == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "hotkey handle is null");
    *handle = {};
    constexpr std::uint32_t known_flags = abi::kHOTKEY_V1_ALLOW_EXTRA_MODIFIERS |
        abi::kHOTKEY_V1_ALLOW_WHILE_UI_CAPTURED |
        abi::kHOTKEY_V1_ONLY_WHILE_UI_CAPTURED
#if ABC_SDK_HOTKEY_HAS_CONSUME_GAME_INPUT
        | abi::kHOTKEY_V1_CONSUME_GAME_INPUT
#endif
        ;
    if (spec == nullptr || spec->struct_size < sizeof(*spec) || callback == nullptr ||
        spec->virtual_key == 0 || spec->virtual_key >= abc::kInputKeyCount ||
        (spec->modifiers & ~static_cast<std::uint32_t>(abc::ToMask(abc::InputModifier::Shift) |
            abc::ToMask(abc::InputModifier::Control) |
            abc::ToMask(abc::InputModifier::Alt) |
            abc::ToMask(abc::InputModifier::Super))) != 0 ||
        (spec->flags & ~known_flags) != 0 ||
        ((spec->flags & abi::kHOTKEY_V1_ALLOW_WHILE_UI_CAPTURED) != 0 &&
         (spec->flags & abi::kHOTKEY_V1_ONLY_WHILE_UI_CAPTURED) != 0)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "hotkey spec is invalid");
    }
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (context.input == nullptr) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "input is not ready");
        abc::HotkeySpec request;
        request.id = std::string(ServiceString(spec->id));
        request.trigger = abc::InputControl::ForKey(static_cast<abc::InputKey>(spec->virtual_key));
        request.modifiers = spec->modifiers;
        request.exact_modifiers = (spec->flags & abi::kHOTKEY_V1_ALLOW_EXTRA_MODIFIERS) == 0;
#if ABC_SDK_HOTKEY_HAS_CONSUME_GAME_INPUT
        request.consume_game_input = (spec->flags & abi::kHOTKEY_V1_CONSUME_GAME_INPUT) != 0;
#endif
        request.capture_policy = (spec->flags & abi::kHOTKEY_V1_ALLOW_WHILE_UI_CAPTURED) != 0
            ? abc::HotkeyCapturePolicy::AllowWhileUiCaptured
            : (spec->flags & abi::kHOTKEY_V1_ONLY_WHILE_UI_CAPTURED) != 0
                ? abc::HotkeyCapturePolicy::OnlyWhileUiCaptured
                : abc::HotkeyCapturePolicy::RespectUiCapture;
        const std::shared_ptr<abc::PluginScope> scope = context.scope;
        const std::uint64_t generation = context.generation;
        const auto registration = context.input->RegisterHotkey(
            scope, std::move(request),
            [scope, generation, callback, callback_user](const abc::HotkeyEvent& event) {
                auto callback_scope = scope->AcquireCallback(generation);
                if (!callback_scope) return;
                ScopedPluginCallback activation(scope, generation, false);
                abi::InputSnapshotV1 snapshot{};
                PopulateInputSnapshot(event.snapshot, snapshot);
                snapshot.capture_flags = ToInputCaptureFlags(event.ui_capture.state.flags);
                callback(callback_user, {event.handle.value, generation}, &snapshot);
            });
        if (!registration) {
            return StatusV1(
                registration.status == abc::HotkeyRegistrationStatus::Conflict
                    ? abi::kSTATUS_V1_CONFLICT
                    : registration.status == abc::HotkeyRegistrationStatus::DispatcherUnavailable
                        ? abi::kSTATUS_V1_UNAVAILABLE
                        : abi::kSTATUS_V1_INVALID_ARGUMENT,
                registration.status == abc::HotkeyRegistrationStatus::Conflict
                    ? "hotkey conflicts with an existing binding"
                    : "hotkey registration failed");
        }
        *handle = {registration.handle.value, context.generation};
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL ReleaseHotkeyV1(
    void* user, const abi::GenerationHandleV1 handle) {
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (context.input == nullptr || !ValidGenerationHandle(context, handle) ||
            !context.input->ReleaseHotkey(context.scope, {handle.id})) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "hotkey handle is not live");
        }
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL InputCaptureStateV1(void* user, std::uint32_t* flags) {
    if (flags == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "capture flags are null");
    *flags = abi::kINPUT_CAPTURE_V1_NONE;
    return InvokeUiResourceService(user, [&](PluginServiceContext& context) {
        if (!IsActiveDrawResourceCallback(context)) {
            return StatusV1(
                abi::kSTATUS_V1_UNAVAILABLE,
                "input capture state is only available during draw");
        }
        if (context.input == nullptr) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "input is not ready");
        if (const auto capture = context.input->UiCapture()) {
            *flags = ToInputCaptureFlags(capture->state.flags);
        }
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 JsonCopyString(
    const std::string_view source, char* destination, std::size_t* inout_size) noexcept {
    if (inout_size == nullptr) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "result size is required");
    }
    const std::size_t required = source.size() + 1U;
    if (destination == nullptr) {
        *inout_size = required;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (*inout_size < required) {
        *inout_size = required;
        return StatusV1(abi::kSTATUS_V1_BUFFER_TOO_SMALL, "destination is too small");
    }
    if (!source.empty()) std::memcpy(destination, source.data(), source.size());
    destination[source.size()] = '\0';
    *inout_size = required;
    return StatusV1(abi::kSTATUS_V1_OK);
}

void EraseJsonNode(PluginServiceContext* context, const std::uint64_t id) noexcept {
    if (context == nullptr) return;
    try {
        std::scoped_lock lock(context->json_mutex);
        context->json_nodes.erase(id);
    } catch (...) {
    }
}

abi::StatusV1 RegisterJsonNode(
    PluginServiceContext& context, std::shared_ptr<nlohmann::json> root,
    nlohmann::json* value, abi::GenerationHandleV1* handle) noexcept {
    auto token = std::make_shared<std::uint64_t>(0);
    const std::uint64_t resource =
        context.scope->Register(
            abc::PluginResourceKind::Json, ABC_SERVICE_ID("json.value"),
            [&context, token] { EraseJsonNode(&context, *token); });
    if (resource == 0) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    }
    *token = resource;
    {
        std::scoped_lock lock(context.json_mutex);
        context.json_nodes.insert_or_assign(
            resource, JsonNode{std::move(root), value});
    }
    *handle = {resource, context.generation};
    return StatusV1(abi::kSTATUS_V1_OK);
}

template <typename Callback>
abi::StatusV1 InvokeJsonService(void* user, Callback&& callback) noexcept {
    auto* context = static_cast<PluginServiceContext*>(user);
    if (!ValidServiceContext(context)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin JSON context is invalid");
    }
    auto lease = AcquireServiceCallback(context);
    if (!lease) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    try {
        return callback(*context);
    } catch (...) {
        return StatusV1(abi::kSTATUS_V1_FAILED, "JSON service failed");
    }
}

bool FindJsonNode(
    PluginServiceContext& context, const abi::GenerationHandleV1 handle,
    JsonNode& node) noexcept {
    if (handle.id == 0 || handle.generation != context.generation) return false;
    std::scoped_lock lock(context.json_mutex);
    const auto found = context.json_nodes.find(handle.id);
    if (found == context.json_nodes.end() || found->second.value == nullptr) return false;
    node = found->second;
    return true;
}

abi::StatusV1 ABC_CALL JsonParseV1(
    void* user, const abi::StringViewV1 document,
    abi::GenerationHandleV1* handle) {
    if (handle == nullptr || (document.data == nullptr && document.size != 0)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON document is invalid");
    }
    *handle = {};
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        if (document.size == 0 || document.data == nullptr) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON document is empty");
        }
        auto root = std::make_shared<nlohmann::json>(
            nlohmann::json::parse(document.data, document.data + document.size));
        auto* value = root.get();
        return RegisterJsonNode(context, std::move(root), value, handle);
    });
}

abi::StatusV1 ABC_CALL JsonReleaseV1(
    void* user, const abi::GenerationHandleV1 handle) {
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        if (handle.id == 0 || handle.generation != context.generation) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON handle is invalid");
        }
        return context.scope->Release(handle.id)
            ? StatusV1(abi::kSTATUS_V1_OK)
            : StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON handle is not live");
    });
}

abi::StatusV1 ABC_CALL LoadProfileV1(
    void* user, const abi::StringViewV1 relative_path,
    abi::GenerationHandleV1* document) {
    if (document == nullptr)
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "profile arguments are invalid");
    *document = {};
    if (relative_path.data == nullptr)
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "profile arguments are invalid");
    if (IsSynchronousStateIoForbidden())
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "profile loading is unavailable from game or render callbacks");
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        auto result = abc::LoadPluginProfile(context.profile_package_directory, ServiceString(relative_path), context.profile_variant);
        if (!result) {
            LogV1(user, abi::kCORE_LOG_LEVEL_V1_WARNING,
                {result.error.data(), result.error.size()});
            return StatusV1(result.code, "profile could not be read or failed schema validation");
        }
        auto* root = result.document.get();
        return RegisterJsonNode(context, std::move(result.document), root, document);
    });
}

abi::StatusV1 ABC_CALL JsonKindV1(
    void* user, const abi::GenerationHandleV1 handle, std::uint32_t* kind) {
    if (kind == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "kind is null");
    *kind = abi::kJSON_V1_NULL;
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        JsonNode node;
        if (!FindJsonNode(context, handle, node)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON handle is not live");
        }
        switch (node.value->type()) {
        case nlohmann::json::value_t::null: *kind = abi::kJSON_V1_NULL; break;
        case nlohmann::json::value_t::boolean: *kind = abi::kJSON_V1_BOOLEAN; break;
        case nlohmann::json::value_t::number_integer:
        case nlohmann::json::value_t::number_unsigned:
        case nlohmann::json::value_t::number_float: *kind = abi::kJSON_V1_NUMBER; break;
        case nlohmann::json::value_t::string: *kind = abi::kJSON_V1_STRING; break;
        case nlohmann::json::value_t::array: *kind = abi::kJSON_V1_ARRAY; break;
        case nlohmann::json::value_t::object: *kind = abi::kJSON_V1_OBJECT; break;
        default: *kind = abi::kJSON_V1_NULL; break;
        }
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL JsonBooleanV1(
    void* user, const abi::GenerationHandleV1 handle, std::int32_t* value) {
    if (value == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "value is null");
    *value = 0;
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        JsonNode node;
        if (!FindJsonNode(context, handle, node)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON handle is not live");
        }
        if (!node.value->is_boolean()) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON value is not boolean");
        }
        *value = node.value->get<bool>() ? 1 : 0;
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL JsonNumberV1(
    void* user, const abi::GenerationHandleV1 handle, double* value) {
    if (value == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "value is null");
    *value = 0.0;
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        JsonNode node;
        if (!FindJsonNode(context, handle, node)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON handle is not live");
        }
        if (!node.value->is_number()) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON value is not a number");
        }
        *value = node.value->get<double>();
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL JsonStringV1(
    void* user, const abi::GenerationHandleV1 handle,
    char* destination, std::size_t* inout_size) {
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        JsonNode node;
        if (!FindJsonNode(context, handle, node)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON handle is not live");
        }
        if (!node.value->is_string()) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON value is not a string");
        }
        return JsonCopyString(node.value->get_ref<const std::string&>(), destination, inout_size);
    });
}

abi::StatusV1 ABC_CALL JsonArraySizeV1(
    void* user, const abi::GenerationHandleV1 handle, std::size_t* size) {
    if (size == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "size is null");
    *size = 0;
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        JsonNode node;
        if (!FindJsonNode(context, handle, node)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON handle is not live");
        }
        if (!node.value->is_array()) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON value is not an array");
        }
        *size = node.value->size();
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL JsonArrayItemV1(
    void* user, const abi::GenerationHandleV1 handle, const std::size_t index,
    abi::GenerationHandleV1* child) {
    if (child == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "child is null");
    *child = {};
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        JsonNode node;
        if (!FindJsonNode(context, handle, node)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON handle is not live");
        }
        if (!node.value->is_array()) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON value is not an array");
        }
        if (index >= node.value->size()) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON array index is out of range");
        }
        return RegisterJsonNode(context, node.root, &(*node.value)[index], child);
    });
}

abi::StatusV1 ABC_CALL JsonObjectSizeV1(
    void* user, const abi::GenerationHandleV1 handle, std::size_t* size) {
    if (size == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "size is null");
    *size = 0;
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        JsonNode node;
        if (!FindJsonNode(context, handle, node)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON handle is not live");
        }
        if (!node.value->is_object()) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON value is not an object");
        }
        *size = node.value->size();
        return StatusV1(abi::kSTATUS_V1_OK);
    });
}

abi::StatusV1 ABC_CALL JsonObjectKeyAtV1(
    void* user, const abi::GenerationHandleV1 handle, const std::size_t index,
    char* destination, std::size_t* inout_size) {
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        JsonNode node;
        if (!FindJsonNode(context, handle, node)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON handle is not live");
        }
        if (!node.value->is_object()) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON value is not an object");
        }
        std::size_t current = 0;
        for (auto iterator = node.value->begin(); iterator != node.value->end(); ++iterator) {
            if (current++ == index) {
                return JsonCopyString(iterator.key(), destination, inout_size);
            }
        }
        return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON object index is out of range");
    });
}

abi::StatusV1 ABC_CALL JsonObjectFindV1(
    void* user, const abi::GenerationHandleV1 handle,
    const abi::StringViewV1 key, abi::GenerationHandleV1* child) {
    if (child == nullptr || key.data == nullptr) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON object lookup is invalid");
    }
    *child = {};
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        JsonNode node;
        if (!FindJsonNode(context, handle, node)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON handle is not live");
        }
        if (!node.value->is_object()) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "JSON value is not an object");
        }
        auto found = node.value->find(std::string(key.data, key.size));
        if (found == node.value->end()) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON object key is missing");
        }
        return RegisterJsonNode(context, node.root, &found.value(), child);
    });
}

abi::StatusV1 ABC_CALL JsonSerializeV1(
    void* user, const abi::GenerationHandleV1 handle,
    char* destination, std::size_t* inout_size) {
    return InvokeJsonService(user, [&](PluginServiceContext& context) {
        JsonNode node;
        if (!FindJsonNode(context, handle, node)) {
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "JSON handle is not live");
        }
        return JsonCopyString(node.value->dump(), destination, inout_size);
    });
}

abi::StatusV1 ABC_CALL QueryServiceV1(
    void* host_context, abi::StringViewV1 service_id,
    std::uint32_t minimum_version, const void** service) {
    try {
    if (service == nullptr || service_id.data == nullptr) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT);
    }
    *service = nullptr;
    const std::string_view id(service_id.data, service_id.size);
    auto* context = static_cast<PluginServiceContext*>(host_context);
    if (!ValidServiceContext(context)) {
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    }
    auto callback = AcquireServiceCallback(context);
    if (!callback) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    }
    const auto native_prefix = ABC_TEXT(ABC_BRAND_SERVICE_PFX);
    if (!id.starts_with(native_prefix))
        return StatusV1(abi::kSTATUS_V1_PERMISSION_DENIED, "service prefix is not granted");
    if (!context->capabilities.AuthorizeService(id).allowed) {
        return StatusV1(
            abi::kSTATUS_V1_PERMISSION_DENIED,
            "service capability is not granted");
    }
    if (id == abi::kCORE_SERVICE_V1_ID &&
        minimum_version <= context->core.service_version) {
        *service = &context->core;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kPLUGIN_STATE_SERVICE_V1_ID &&
        minimum_version <= context->plugin_state.service_version) {
        *service = &context->plugin_state;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kCONFIG_SERVICE_V1_ID &&
        minimum_version <= context->config.service_version) {
        *service = &context->config;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kSTORAGE_SERVICE_V1_ID &&
        minimum_version <= context->storage.service_version) {
        *service = &context->storage;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kJSON_SERVICE_V1_ID &&
        minimum_version <= context->json.service_version) {
        *service = &context->json;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kPROFILE_SERVICE_V1_ID &&
        minimum_version <= context->profile.service_version) {
        *service = &context->profile;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kRUNTIME_INFO_SERVICE_V1_ID &&
        minimum_version <= context->runtime_info.service_version) {
        *service = &context->runtime_info;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kLOCALIZATION_SERVICE_V1_ID &&
        minimum_version <= context->localization.service_version) {
        *service = &context->localization;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kDIAGNOSTICS_SERVICE_V1_ID &&
        minimum_version <= context->diagnostics.service_version) {
        *service = &context->diagnostics;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kSCHEDULER_SERVICE_V1_ID &&
        minimum_version <= context->scheduler.service_version) {
        *service = &context->scheduler;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kGAME_LIFECYCLE_SERVICE_V1_ID &&
        minimum_version <= context->game_lifecycle.service_version) {
        *service = &context->game_lifecycle;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kIPC_SERVICE_V1_ID &&
        minimum_version <= context->ipc_service.service_version) {
        *service = &context->ipc_service;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kCOMMANDS_SERVICE_V1_ID &&
        minimum_version <= context->commands.service_version) {
        *service = &context->commands;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kWEBSOCKET_SERVICE_V1_ID) {
        if (minimum_version <= context->websocket.service_version &&
            QueryWebSocketProvider(*context->manager)) {
            *service = &context->websocket;
            return StatusV1(abi::kSTATUS_V1_OK);
        }
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "websocket service is not ready");
    }
    if (id == abi::kWEB_SERVICE_V1_ID &&
        minimum_version <= context->web.service_version && QueryWebProvider() != nullptr) {
        *service = &context->web;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kNOTIFICATIONS_SERVICE_V1_ID &&
        minimum_version <= context->notifications.service_version) {
        *service = &context->notifications;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kSIGNATURE_SERVICE_V3_ID && minimum_version == abi::kSIGNATURE_SERVICE_V3_VERSION) {
        *service = &context->signature_v3;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kSIGNATURE_SERVICE_V2_ID && minimum_version == abi::kSIGNATURE_SERVICE_V2_VERSION) {
        *service = &context->signature_v2;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kSIGNATURE_SERVICE_V1_ID &&
        minimum_version <= context->signature.service_version) {
        *service = &context->signature;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kHOOK_SERVICE_V2_ID && minimum_version == 2) {
        *service = &context->hook_v2;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kHOOK_SERVICE_V1_ID &&
        minimum_version <= context->hook.service_version) {
        *service = &context->hook;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kPATCH_SERVICE_V1_ID &&
        minimum_version <= context->patch.service_version) {
        *service = &context->patch;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kWINDOW_SERVICE_V1_ID &&
        minimum_version <= context->window.service_version) {
        *service = &context->window;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kFONT_SERVICE_V1_ID &&
        minimum_version <= context->font.service_version) {
        *service = &context->font;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kTEXTURE_SERVICE_V1_ID &&
        minimum_version <= context->texture.service_version) {
        *service = &context->texture;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
#if ABC_SDK_HAS_GPU_TEXTURE
    if (id == abi::kGPU_TEXTURE_SERVICE_V1_ID &&
        minimum_version <= context->gpu_texture.service_version) {
        *service = &context->gpu_texture;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
#endif
#if ABC_SDK_HAS_MCP && ABC_ENABLE_MCP
    if (id == abi::kMCP_SERVICE_V1_ID && minimum_version <= context->mcp_service.service_version) {
        *service = &context->mcp_service; return StatusV1(abi::kSTATUS_V1_OK);
    }
#endif
    if (id == abi::kINPUT_SERVICE_V1_ID &&
        minimum_version <= context->input_service.service_version) {
        *service = &context->input_service;
        return StatusV1(abi::kSTATUS_V1_OK);
    }
    if (id == abi::kUI_SERVICE_V1_ID) {
        const abi::UiServiceV1* ui = context->manager->UiService();
        if (ui != nullptr && ui->service_version >= minimum_version) {
            if (context->ui == nullptr || context->ui->service_version < minimum_version) {
                return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "requested UI version is not ready");
            }
            *service = context != nullptr && context->ui != nullptr
                ? static_cast<const void*>(context->ui)
                : static_cast<const void*>(ui);
            return StatusV1(abi::kSTATUS_V1_OK);
        }
    }
    const auto suffix = id.substr(native_prefix.size());
    for (const auto& extension : context->extensions) {
        const auto status = extension.extension->QueryService(
            extension.context.get(), suffix, minimum_version, service);
        if (status.code != abi::kSTATUS_V1_NOT_FOUND) return status;
        *service = nullptr;
    }
    return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "service is not ready");
    } catch (...) {
        if (service) *service = nullptr;
        return StatusV1(abi::kSTATUS_V1_FAILED, "service query failed");
    }
}

bool RecoverPluginUiStack(
    PluginUiProxyContext& proxy, PluginServiceContext& services) noexcept {
    UiStackTracker* const stack = proxy.ui_stack;
    bool unbalanced = stack == nullptr || stack->mismatch ||
        (stack != nullptr && !stack->entries.empty());

    const auto end_window = [&]() noexcept {
        // An overlay-only draw opened no host window, so there is none to close.
        if (proxy.overlay_only) return;
        if (proxy.service == nullptr || proxy.service->end_window == nullptr) return;
        try {
            proxy.service->end_window(proxy.service->user);
        } catch (...) {
        }
    };
    const auto end_child = [&]() noexcept {
        if (!HasUiField<decltype(abi::UiServiceV1::end_child)>(
                proxy.service, offsetof(abi::UiServiceV1, end_child)) ||
            proxy.service->end_child == nullptr) {
            return;
        }
        try {
            proxy.service->end_child(proxy.service->user);
        } catch (...) {
        }
    };
    const auto end_table = [&]() noexcept {
        if (!HasUiField<decltype(abi::UiServiceV1::end_table)>(
                proxy.service, offsetof(abi::UiServiceV1, end_table)) ||
            proxy.service->end_table == nullptr) {
            return;
        }
        try {
            proxy.service->end_table(proxy.service->user);
        } catch (...) {
        }
    };
    const auto end_menu = [&]() noexcept {
        if (!HasUiField<decltype(abi::UiServiceV1::end_menu)>(
                proxy.service, offsetof(abi::UiServiceV1, end_menu)) ||
            proxy.service->end_menu == nullptr) {
            return;
        }
        try {
            proxy.service->end_menu(proxy.service->user);
        } catch (...) {
        }
    };
    const auto end_popup = [&]() noexcept {
        if (!HasUiField<decltype(abi::UiServiceV1::end_popup)>(
                proxy.service, offsetof(abi::UiServiceV1, end_popup)) ||
            proxy.service->end_popup == nullptr) {
            return;
        }
        try {
            proxy.service->end_popup(proxy.service->user);
        } catch (...) {
        }
    };

    if (stack != nullptr) {
        while (!stack->entries.empty()) {
            const UiStackEntry entry = stack->entries.back();
            stack->entries.pop_back();
            switch (entry.kind) {
            case UiStackEntryKind::Window:
                end_window();
                break;
            case UiStackEntryKind::ScopedWindow:
                end_window();
                if (!services.open_windows.empty() &&
                    services.open_windows.back() == entry.resource) {
                    services.open_windows.pop_back();
                } else {
                    stack->MarkMismatch();
                }
                break;
            case UiStackEntryKind::Child:
                end_child();
                break;
            case UiStackEntryKind::Table:
                end_table();
                break;
            case UiStackEntryKind::TabItem:
                if (HasUiField<decltype(abi::UiServiceV1::end_tab_item)>(
                        proxy.service, offsetof(abi::UiServiceV1, end_tab_item)) &&
                    proxy.service->end_tab_item != nullptr) {
                    try { proxy.service->end_tab_item(proxy.service->user); } catch (...) {}
                }
                break;
            case UiStackEntryKind::TabBar:
                if (HasUiField<decltype(abi::UiServiceV1::end_tab_bar)>(
                        proxy.service, offsetof(abi::UiServiceV1, end_tab_bar)) &&
                    proxy.service->end_tab_bar != nullptr) {
                    try { proxy.service->end_tab_bar(proxy.service->user); } catch (...) {}
                }
                break;
            case UiStackEntryKind::Menu:
                end_menu();
                break;
            case UiStackEntryKind::Popup:
                end_popup();
                break;
            case UiStackEntryKind::Font:
                if (services.manager != nullptr) {
                    try {
                        static_cast<void>(services.manager->PopUiFont());
                    } catch (...) {
                    }
                }
                if (!services.pushed_fonts.empty() &&
                    services.pushed_fonts.back() == entry.resource) {
                    services.pushed_fonts.pop_back();
                } else {
                    stack->MarkMismatch();
                }
                break;
            }
        }
        unbalanced = unbalanced || stack->mismatch;
        stack->Reset();
    }

    // The tracker is authoritative for normal operation.  These fallbacks keep
    // a generation from contaminating the next draw if a host table was swapped
    // while a scoped resource was live.
    while (!services.open_windows.empty()) {
        end_window();
        services.open_windows.pop_back();
        unbalanced = true;
    }
    while (!services.pushed_fonts.empty()) {
        if (services.manager != nullptr) {
            try {
                static_cast<void>(services.manager->PopUiFont());
            } catch (...) {
            }
        }
        services.pushed_fonts.pop_back();
        unbalanced = true;
    }
    return unbalanced;
}

enum class ActivationWait { None, Dependency, Service };

}  // namespace

#if ABC_SDK_HAS_UE5
bool ScopedPlatformServices::IsCurrentGameCallback(const PluginScope& scope) noexcept {
    const auto* frame = g_callback_frame.Get();
    return g_log_thread_domain.Get() == LogThreadDomain::Game && frame &&
        frame->scope.get() == &scope && frame->generation == scope.Generation();
}
#endif

struct PluginManager::LoadedPlugin {
    std::unique_ptr<IPluginModule> module;
    abi::PluginDescriptorV1 descriptor_v1{};
    void* plugin_context{};
    ActivationWait activation_wait{};
    [[nodiscard]] bool Waiting() const noexcept { return activation_wait != ActivationWait::None; }
    bool loaded{};
    bool activation_rollback_failed{};
    bool started{};
    bool faulted{};
    // Lifecycle only. A queued update can become locked after the watcher
    // handed it off. Retiring this generation also cancels its retry.
    std::uint64_t publication_retry_ms{};
    std::filesystem::path pending_provider;
    [[nodiscard]] bool UsesLiveManifest() const noexcept {
        return publication_retry_ms || !pending_provider.empty() || view.restored_after_failed_reload;
    }
    bool capability_audit_logged{};
    bool localization_catalog_loaded{};
    // Reason the host last parked this generation in the waiting-for-service state. The
    // periodic retry keeps hitting the same reason, so only a changed reason is logged again
    // instead of writing one line every five seconds for the rest of the session.
    std::string waiting_detail;
    PluginView view;
    std::filesystem::path shadow;
    abc::PluginShadowGeneration shadow_generation;
    CallbackMetrics update_metrics;
    CallbackMetrics draw_metrics;
    CallbackMetrics overlay_metrics;
    UiStackTracker ui_stack;
    PluginServiceContext service_context;
    abi::HostApiV1 host_api{};
    PluginUiProxyContext ui_proxy_context;
    abi::UiServiceV1 ui_proxy{};
    std::shared_ptr<abc::PluginScope> scope;
    std::atomic<std::uint64_t> reconciled_window_generation{0};
    std::atomic<std::uint64_t> reconciled_persistence_epoch{0};

    void MarkFaulted() {
        faulted = true;
#if ABC_SDK_HAS_UE5
        // A faulted generation gets no more Game callbacks to yield ownership.
        if (scope && service_context.platform)
            static_cast<void>(service_context.platform->RequestCameraControl(*scope, 0));
#endif
    }
};

struct UiResourceWorkerGate final {
    struct Pending final {
        std::shared_ptr<abc::PluginScope> scope;
        abc::UiResourceHandle handle;
        abc::UiResourceKind kind{abc::UiResourceKind::Font};
    };

    std::mutex mutex;
    // A canonical resource can have several scope leases while one Worker job
    // is queued. Keep every candidate so releasing the most recently queued
    // duplicate cannot strand an earlier live lease in Queued state.
    std::unordered_map<std::uint64_t, std::vector<Pending>> pending_resources;
};

void AddUiResourceWorkerCandidate(
    std::vector<UiResourceWorkerGate::Pending>& candidates,
    UiResourceWorkerGate::Pending candidate) {
    const auto existing = std::find_if(
        candidates.begin(), candidates.end(),
        [&candidate](const UiResourceWorkerGate::Pending& current) {
            return current.handle == candidate.handle;
        });
    if (existing != candidates.end()) {
        *existing = std::move(candidate);
    } else {
        candidates.push_back(std::move(candidate));
    }
}

// The lease is captured when a Worker callback is posted, rather than being
// constructed inside that callback. Dispatcher cancellation destroys queued
// callbacks without invoking them, so this is what releases both the gate and
// any resource-scoped staging reservation on every terminal path.
class UiResourceWorkerGateLease final {
public:
    UiResourceWorkerGateLease(
        std::shared_ptr<abc::IPluginUiResourceRegistry> registry,
        std::shared_ptr<UiResourceWorkerGate> gate, const std::uint64_t resource_id,
        const abc::UiResourceKind kind) noexcept
        : registry_(std::move(registry)), gate_(std::move(gate)), resource_id_(resource_id),
          kind_(kind) {}

    ~UiResourceWorkerGateLease() { Finalize(true); }

    UiResourceWorkerGateLease(const UiResourceWorkerGateLease&) = delete;
    UiResourceWorkerGateLease& operator=(const UiResourceWorkerGateLease&) = delete;

    void Activate() noexcept { active_ = true; }
    void Complete() noexcept { Finalize(false); }
    void Fail() noexcept { Finalize(true); }

    [[nodiscard]] std::optional<UiResourceWorkerGate::Pending> CurrentLive() const noexcept {
        std::vector<UiResourceWorkerGate::Pending> candidates;
        try {
            if (!active_ || gate_ == nullptr || registry_ == nullptr) return std::nullopt;
            {
                std::scoped_lock lock(gate_->mutex);
                const auto found = gate_->pending_resources.find(resource_id_);
                if (found == gate_->pending_resources.end()) return std::nullopt;
                candidates = found->second;
            }
            for (auto candidate = candidates.rbegin(); candidate != candidates.rend(); ++candidate) {
                if (candidate->scope == nullptr || !candidate->handle) continue;
                const auto state = registry_->ResourceState(candidate->scope, candidate->handle);
                if (state && state->kind == kind_ && state->resource_id == resource_id_ &&
                    state->state != abc::UiResourceState::Revoked) {
                    return *candidate;
                }
            }
        } catch (...) {
        }
        return std::nullopt;
    }

private:
    void Finalize(const bool mark_failed) noexcept {
        std::vector<UiResourceWorkerGate::Pending> pending;
        try {
            if (!active_ || gate_ == nullptr) return;
            active_ = false;
            std::scoped_lock lock(gate_->mutex);
            const auto found = gate_->pending_resources.find(resource_id_);
            if (found == gate_->pending_resources.end()) return;
            pending = std::move(found->second);
            gate_->pending_resources.erase(found);
        } catch (...) {
            return;
        }
        if (!mark_failed || registry_ == nullptr) return;
        for (auto candidate = pending.rbegin(); candidate != pending.rend(); ++candidate) {
            if (candidate->scope == nullptr || !candidate->handle) continue;
            if (kind_ == abc::UiResourceKind::Font &&
                registry_->MarkFontFailed(candidate->scope, candidate->handle)) {
                return;
            }
            if (kind_ == abc::UiResourceKind::Texture &&
                registry_->MarkTextureFailed(candidate->scope, candidate->handle)) {
                return;
            }
        }
    }

    std::shared_ptr<abc::IPluginUiResourceRegistry> registry_;
    std::shared_ptr<UiResourceWorkerGate> gate_;
    std::uint64_t resource_id_{};
    abc::UiResourceKind kind_{abc::UiResourceKind::Font};
    bool active_{};
};

struct UiResourceWorkerStagingAdmission final {
    abc::IPluginUiResourceRegistry& registry;
    const UiResourceWorkerGateLease& worker;
    const UiResourceWorkerGate::Pending& target;
    std::size_t base_bytes{};

    [[nodiscard]] static bool Reserve(void* user, const std::size_t byte_count) noexcept {
        const auto* admission = static_cast<const UiResourceWorkerStagingAdmission*>(user);
        if (!admission || byte_count > (std::numeric_limits<std::size_t>::max)() - admission->base_bytes) {
            return false;
        }
        const auto bytes = admission->base_bytes + byte_count;
        const auto& target = admission->target;
        if (admission->registry.ReserveResourceStaging(target.scope, target.handle, bytes)) return true;
        // A duplicate may have been released during file or image inspection.
        // Only look up another lease on failure, never retry the same handle.
        const auto live = admission->worker.CurrentLive();
        return live && live->handle != target.handle &&
            admission->registry.ReserveResourceStaging(live->scope, live->handle, bytes);
    }

    [[nodiscard]] abc::UiResourceAllocationAdmission Callback() noexcept {
        return {this, &Reserve};
    }
};

PluginManager::PluginManager(
    std::filesystem::path root,
    std::filesystem::path plugin_directory,
    abc::CoreMemoryServices memory_services,
    PluginCallbackBudgets callback_budgets,
    std::shared_ptr<abc::StructuredLogger> logger,
    abc::HotkeyDispatcher input_dispatcher,
    UiResourceWorkerDispatcher ui_resource_worker_dispatcher,
    abc::IpcPost ipc_post,
    std::unique_ptr<abc::HookBackend> hook_backend,
    std::shared_ptr<abc::HookManager> hooks,
    PluginHostOptions options,
    PluginUiServicesFactory ui_services_factory)
    : host_options_(std::move(options)),
      root_(std::filesystem::absolute(root)),
      plugin_directory_(plugin_directory.is_absolute() ? std::move(plugin_directory)
                                                        : root_ / plugin_directory),
      memory_services_(abc::NormalizeCoreMemoryServices(std::move(memory_services))),
      callback_budgets_(callback_budgets),
      logger_(std::move(logger)),
       file_watcher_(plugin_directory_),
      enablement_file_watcher_(root_ / L"config", L"plugin-enablement.json"),
      enablement_store_(EnablementFor(root_)),
       ui_window_state_file_(root_ / L"state" / L"ui-window-state.json"),
       ui_resource_worker_dispatcher_(std::move(ui_resource_worker_dispatcher)),
       ui_resource_worker_gate_(std::make_shared<UiResourceWorkerGate>()),
       lifecycle_ledger_(std::make_shared<abc::ResourceLedger>()),
      platform_services_(CreatePlatformServices(
          memory_services_, lifecycle_ledger_, std::move(hook_backend), std::move(hooks))),
      ipc_registry_(std::make_unique<abc::IpcRegistry>(ipc_post)) {
    if (g_manager != nullptr || g_process_quarantined) {
        throw std::logic_error("only one PluginManager may be active at a time");
    }
    if (!ui_services_factory) throw std::invalid_argument("plugin UI services factory is required");
    ui_services_ = ui_services_factory(std::move(input_dispatcher));
    if (!ui_services_.input || !ui_services_.resources || !ui_services_.read_bytes ||
        !ui_services_.read_handle || !ui_services_.decode_image)
        throw std::invalid_argument("plugin UI services bundle is incomplete");
    input_service_ = ui_services_.input;
    ui_resources_ = ui_services_.resources;
    if (!host_options_.module_loader)
        host_options_.module_loader = std::make_shared<Win32LoadLibraryPluginModuleLoader>();
    PluginCapabilityPolicyBuilder capabilities;
    for (const auto& extension : host_options_.extensions) {
        if (!extension) throw std::invalid_argument("plugin service extension is null");
        extension->RegisterCapabilities(capabilities);
    }
    capability_policy_ = capabilities.Build();
#if ABC_SDK_HAS_MCP && ABC_ENABLE_MCP
    mcp_service_ = std::make_unique<abc::McpService>(
        [post = std::move(ipc_post)](const std::shared_ptr<abc::PluginScope>& scope,
            std::uint32_t domain, std::function<void()> work) {
            if (!post || !scope) return false;
            const auto affinity = domain == abi::kMCP_DOMAIN_V1_GAME ? abi::kIPC_AFFINITY_V1_GAME
                : domain == abi::kMCP_DOMAIN_V1_WORKER ? abi::kIPC_AFFINITY_V1_WORKER
                : abi::kIPC_AFFINITY_V1_LIFECYCLE;
            return post(affinity, scope->Owner(), scope->Generation(), std::move(work));
        });
#endif
    cache_owner_ = AcquirePluginCacheOwner(plugin_directory_);
    shadow_store_.emplace(cache_owner_->directory / L"packages",
        PluginShadowStoreOptions{host_options_.atomic_shadow_publish});
    if (host_options_.reclaim_cache_on_startup)
        ReclaimStalePluginCaches(plugin_directory_ / L".cache", {}, {});
    g_manager = this;
#if ABC_SDK_HAS_MCP && ABC_ENABLE_MCP
    static_cast<void>(mcp_service_->Start());
#endif
    LoadPersistentUiWindowState();
    std::string state_error;
    if (!enablement_store_.Load(&state_error)) {
        Log(abi::kCORE_LOG_LEVEL_V1_ERROR, "plugin enablement load failed: " + state_error);
    }
}

PluginManager::~PluginManager() {
#if ABC_SDK_HAS_MCP && ABC_ENABLE_MCP
    mcp_service_->Stop();
#endif
    file_watcher_.Stop();
    enablement_file_watcher_.Stop();
    SavePersistentUiWindowState(true);
    UnloadAll();
    // A quarantined generation can still be executing inside its DLL.  Retain
    // the broker too, so that a late callback cannot dereference a stale
    // service context while the process is winding down.
    if (quarantined_plugins_.empty()) {
        platform_services_.reset();
    } else {
        static_cast<void>(platform_services_.release());
    }
    // A quarantined plugin may still own a thread executing inside its DLL. Keep
    // both its service context and module mapping alive until process teardown.
    const bool process_quarantined = !quarantined_plugins_.empty();
    if (process_quarantined) g_process_quarantined = true;
    for (auto& plugin : quarantined_plugins_) static_cast<void>(plugin.release());
    quarantined_plugins_.clear();
    if (process_quarantined) {
        // A quarantined callback may still read its shadow package. Keep the
        // ownership lock alive with the deliberately retained module mapping.
        static_cast<void>(cache_owner_.release());
    } else {
        cache_owner_.reset();
        std::error_code error;
        std::filesystem::remove(plugin_directory_ / L".cache", error);
    }
    if (g_manager == this) g_manager = nullptr;
}

const void* PluginManager::RawProvider(std::string_view id, std::uint32_t version) const noexcept {
    for (const auto& extension : host_options_.extensions)
        if (const auto* provider = extension->RawProvider(id, version)) return provider;
    return nullptr;
}

std::uint64_t PluginManager::ExtensionsRevision() const noexcept {
    std::uint64_t revision{};
    for (const auto& extension : host_options_.extensions)
        revision = revision * 1099511628211ull + extension->Revision();
    return revision;
}

std::vector<PluginExtensionServiceView> PluginManager::ExtensionServices(bool* complete) const {
    std::vector<PluginExtensionServiceView> result;
    if (complete) *complete = true;
    for (const auto& extension : host_options_.extensions) {
        std::vector<PluginExtensionServiceView> services;
        try {
            services = extension->Services();
        } catch (...) {
            // A product provider can be unavailable while others still serve the shell.
            if (complete) *complete = false;
            continue;
        }
        if (result.empty()) result = std::move(services);
        else result.insert(result.end(), std::make_move_iterator(services.begin()),
            std::make_move_iterator(services.end()));
    }
    return result;
}

void BindPluginDispatchers(PluginManager& plugins, std::weak_ptr<RuntimeSession> session) {
    // A deferred activation retries the same DLL generation. Rollback closed its
    // queue, so reopen it before the retry can register work in the fresh scope.
    plugins.SetGenerationInitializer([session](std::string_view owner, std::uint64_t generation) {
        const auto runtime = session.lock();
        if (!runtime) return false;
        runtime->Dispatchers().SetGeneration(std::string(owner), generation);
        return true;
    });
    plugins.SetQueuedCallbackCanceller([session](std::string_view owner, std::uint64_t generation) {
        if (const auto runtime = session.lock()) {
            static_cast<void>(runtime->Dispatchers().CancelOwnerGeneration(owner, generation));
        }
    });
    plugins.SetGameStopInvoker(
        [session](std::function<void()> operation, std::chrono::milliseconds timeout) -> std::uint32_t {
            const auto runtime = session.lock();
            if (!runtime) return ERROR_NOT_READY;
            return runtime->Dispatchers().Invoke(ExecutionDomain::Game, std::move(operation), timeout);
        });
}

void PluginManager::SetGenerationInitializer(std::function<bool(std::string_view, std::uint64_t)> initializer) {
    generation_initializer_ = std::move(initializer);
}

void PluginManager::SetProfileVariant(std::string variant) { profile_variant_ = std::move(variant); }

void PluginManager::RunLifecycleOperation(
    std::mutex& execution_mutex, std::function<void()> operation) {
    std::unique_lock lock(execution_mutex);
    while (plugin_load_step_in_progress_.load(std::memory_order_acquire)) {
        lock.unlock();
        plugin_load_step_in_progress_.wait(true, std::memory_order_acquire);
        lock.lock();
    }
    g_lifecycle_plugin_lock.Set(&lock);
    try {
        operation();
    } catch (...) {
        g_lifecycle_plugin_lock.Set(nullptr);
        throw;
    }
    g_lifecycle_plugin_lock.Set(nullptr);
}

bool PluginManager::PluginLoadStepInProgress() const noexcept {
    return plugin_load_step_in_progress_.load(std::memory_order_acquire);
}

void PluginManager::RunPluginLoadStep(std::function<void()> operation) {
    auto* const lock = g_lifecycle_plugin_lock.Get();
    if (lock == nullptr) {
        operation();
        return;
    }
    plugin_load_step_in_progress_.store(true, std::memory_order_release);
    lock->unlock();
    try {
        operation();
    } catch (...) {
        lock->lock();
        plugin_load_step_in_progress_.store(false, std::memory_order_release);
        plugin_load_step_in_progress_.notify_all();
        throw;
    }
    lock->lock();
    plugin_load_step_in_progress_.store(false, std::memory_order_release);
    plugin_load_step_in_progress_.notify_all();
}

void PluginManager::Log(abi::CoreLogLevelV1 level, std::string message) {
    LogImpl(level, std::move(message), {}, 0);
}

void PluginManager::LogPlugin(
    abi::CoreLogLevelV1 level,
    std::string message,
    std::string_view plugin_id,
    std::uint64_t generation) {
    LogImpl(level, std::move(message), std::string(plugin_id), generation);
}

void PluginManager::SetTranslator(
    std::shared_ptr<const abc::Translator> translator) noexcept {
    if (!plugins_.empty() || !quarantined_plugins_.empty()) return;
    translator_ = std::move(translator);
}

void PluginManager::LogImpl(
    abi::CoreLogLevelV1 level,
    std::string message,
    std::string plugin_id,
    std::uint64_t generation) {
    std::ostringstream line;
    SYSTEMTIME time{};
    GetLocalTime(&time);
    line << std::setfill('0') << std::setw(2) << time.wHour << ':' << std::setw(2) << time.wMinute
         << ':' << std::setw(2) << time.wSecond << " [pid " << GetCurrentProcessId() << "] ["
         << LevelName(level) << "] ";
    if (!plugin_id.empty()) line << '[' << plugin_id << "] ";
    line << message;
    const std::string rendered = line.str();
    {
        std::scoped_lock events_lock(events_mutex_);
        events_.push_back(rendered);
        if (events_.size() > 256) events_.erase(events_.begin(), events_.begin() + 64);
        events_revision_.fetch_add(1, std::memory_order_release);
    }
    if (logger_ != nullptr) {
        abc::LogDetails details;
        details.thread_domain = g_log_thread_domain.Get();
        details.event_id = plugin_id.empty() ? "plugin.manager" : "plugin.host";
        if (!plugin_id.empty()) {
            details.plugin = abc::PluginLogOwner{
                std::move(plugin_id), generation};
        }
        static_cast<void>(logger_->Log(
            StructuredLevel(level), "plugin-manager", std::move(message),
            std::move(details)));
    }
}

std::vector<std::string> PluginManager::Events() const {
    std::scoped_lock events_lock(events_mutex_);
    return events_;
}

abc::PluginScope::CallbackLease PluginManager::AcquireCallback(
    std::string_view plugin_id, std::uint64_t generation) noexcept {
    const auto found = std::find_if(plugins_.begin(), plugins_.end(), [&](const auto& plugin) {
        return plugin->view.id == plugin_id && plugin->view.generation == generation;
    });
    if (found == plugins_.end() || (*found)->scope == nullptr) return {};
    return (*found)->scope->AcquireCallback(generation);
}

void PluginManager::SetGameStopInvoker(
    std::function<std::uint32_t(std::function<void()>, std::chrono::milliseconds)> invoker) {
    game_stop_invoker_ = std::move(invoker);
}

void PluginManager::SetQueuedCallbackCanceller(
    std::function<void(std::string_view, std::uint64_t)> canceller) {
    queued_callback_canceller_ = std::move(canceller);
}

void PluginManager::SetCallbackEvidenceObserver(
    std::function<void(const PluginCallbackEvidence&)> observer) {
    callback_evidence_observer_ = std::move(observer);
}

void PluginManager::SetUsageObserver(std::function<void(std::vector<PluginUsageObservation>)> observer) {
    usage_observer_ = std::move(observer);
}

std::vector<PluginStopDiagnostic> PluginManager::StopDiagnostics() const {
    std::scoped_lock lock(stop_diagnostics_mutex_);
    return stop_diagnostics_;
}

bool PluginManager::LoadCatalogEntry(const abc::PluginCatalogEntry& entry, ActivationFailure* failure) {
    if (failure) *failure = {};
    if (!entry.manifest) return false;
    abc::PluginShadowResult staged;
    RunPluginLoadStep([&] {
        // Enabling a package stages the current publication. Acknowledge it
        // before staging so edits made by Load or Start remain observable.
        if (entry.MatchesManifestFile(entry.manifest_file)) {
            file_watcher_.ResetPackageBaseline(entry.package_root);
        }
        staged = shadow_store_->Stage(entry);
    });
    return LoadStagedCatalogEntry(entry, std::move(staged), failure);
}

bool PluginManager::LoadStagedCatalogEntry(
    const abc::PluginCatalogEntry& entry, abc::PluginShadowResult staged, ActivationFailure* failure) {
    if (!staged.Ok()) {
        const std::string message = "package shadow failed for " + std::string(entry.Id()) + ": " + staged.error;
        if (failure) *failure = {message};
        Log(abi::kCORE_LOG_LEVEL_V1_ERROR, message);
        return false;
    }
    const std::filesystem::path source = entry.entry_file;
    const std::filesystem::path binary = staged.shadow->entry_file;
    const std::filesystem::path package = entry.package_root;
    return LoadBinary(source, binary, package, std::move(*staged.shadow), failure);
}

// A valid plan can describe a newer package than the DLL on the host.
// Failure blocks a generation. A successful check with a reason means the
// host may keep it loaded, but must defer activation until its providers start.
bool PluginManager::CheckProviders(const abc::PluginManifest& manifest, std::string& reason) const {
    reason.clear();
    for (const auto& dependency : manifest.dependencies) {
        if (dependency.optional) continue;
        const auto provider = std::find_if(plugins_.begin(), plugins_.end(), [&](const auto& plugin) {
            return plugin->view.id == dependency.id && !plugin->faulted;
        });
        if (provider == plugins_.end()) {
            reason = "required dependency is not active: " + dependency.id;
            return false;
        }
        const auto& version = (*provider)->shadow_generation.manifest.version;
        if (!dependency.version_range.Matches(version)) {
            reason = "dependency version conflict: " + dependency.id + " expected " +
                dependency.version_expression + " actual " + version.ToString();
            return false;
        }
        if (!(*provider)->started && reason.empty()) {
            reason = "waiting for required dependency: " + dependency.id;
        }
    }
    return true;
}

bool PluginManager::Activate(LoadedPlugin& plugin) {
    const ScopedLogThreadDomain log_domain(abc::LogThreadDomain::Lifecycle);
    if (plugin.scope == nullptr || plugin.activation_rollback_failed) return false;
    if (generation_initializer_) {
        bool initialized{};
        // SetGeneration may synchronously destroy old task captures. Keep the
        // native UI available to them, just as during Load and Stop callbacks.
        RunPluginLoadStep([&] {
            try { initialized = generation_initializer_(plugin.view.id, plugin.view.generation); } catch (...) {}
        });
        if (!initialized) {
            static_cast<void>(plugin.scope->BeginStop(std::chrono::milliseconds::zero()));
            static_cast<void>(plugin.scope->RevokeAll());
            plugin.activation_wait = ActivationWait::None;
            plugin.faulted = true;
            plugin.view.status_reason = "plugin generation dispatcher is unavailable";
            return false;
        }
    }
    // Deferred activation receives a fresh barrier after the previous attempt
    // closed and drained its scope. Old callback sources remain frozen.
    if (plugin.scope->SourcesFrozen()) {
        plugin.scope = std::make_shared<abc::PluginScope>(
            lifecycle_ledger_, plugin.view.id, plugin.view.generation);
        static_cast<void>(plugin.scope->Register(
            abc::PluginResourceKind::Task, "plugin.update"));
        if (plugin.view.visibility_control) {
            static_cast<void>(plugin.scope->Register(
                abc::PluginResourceKind::Ui, "plugin.draw"));
        }
#if ABC_SDK_HAS_PLUGIN_OVERLAY
        constexpr std::size_t overlay_size =
            offsetof(abi::PluginDescriptorV1, on_overlay) +
            sizeof(plugin.descriptor_v1.on_overlay);
        if (plugin.descriptor_v1.struct_size >= overlay_size &&
            plugin.descriptor_v1.on_overlay != nullptr) {
            static_cast<void>(plugin.scope->Register(
                abc::PluginResourceKind::Ui, "plugin.overlay"));
        }
#endif
    }
    plugin.plugin_context = nullptr;
    plugin.ui_stack.Reset();
    plugin.service_context.manager = this;
    plugin.service_context.ui_proxy_context = &plugin.ui_proxy_context;
    plugin.service_context.ui_stack = &plugin.ui_stack;
    plugin.service_context.plugin_id = plugin.view.id;
    plugin.service_context.generation = plugin.view.generation;
    plugin.service_context.package_directory = plugin.view.package_directory;
    plugin.service_context.profile_package_directory = plugin.shadow_generation.package_root;
    plugin.service_context.profile_variant = profile_variant_;
    plugin.service_context.state_directory = ValidPluginStateId(plugin.view.id)
        ? (root_ / L"state" / L"plugins" /
              WideUtf8(plugin.view.id.c_str())).lexically_normal()
        : std::filesystem::path{};
    plugin.service_context.configuration_directory = ValidPluginStateId(plugin.view.id)
        ? (root_ / L"config" / L"plugins" /
              WideUtf8(plugin.view.id.c_str())).lexically_normal()
        : std::filesystem::path{};
    plugin.service_context.scope = plugin.scope;
    plugin.service_context.platform = platform_services_.get();
    plugin.service_context.ipc = ipc_registry_.get();
    plugin.service_context.ipc_dependencies.clear();
    for (const auto& dependency : plugin.shadow_generation.manifest.dependencies) {
        plugin.service_context.ipc_dependencies.push_back(dependency.id);
    }
    plugin.service_context.ui_resources = ui_resources_.get();
    plugin.service_context.input = input_service_.get();
#if ABC_SDK_HAS_MCP && ABC_ENABLE_MCP
    plugin.service_context.mcp = mcp_service_.get();
#endif
    plugin.service_context.open_windows.clear();
    plugin.service_context.pushed_fonts.clear();
    plugin.service_context.capabilities =
        abc::ResolvePluginCapabilityGrant(&plugin.shadow_generation.manifest, capability_policy_);
    if (!plugin.localization_catalog_loaded) {
        plugin.service_context.localization_locale = translator_ == nullptr
            ? abc::Locale::EnUs
            : translator_->locale();
        abc::PluginCatalogLoadResult localization;
        RunPluginLoadStep([&] {
            localization = abc::LoadPluginCatalog(
                plugin.service_context.localization_locale, plugin.shadow_generation.package_root);
        });
        plugin.service_context.localization_catalog = std::move(localization.catalog);
        plugin.service_context.localization_fallback_logged.store(
            false, std::memory_order_relaxed);
        plugin.localization_catalog_loaded = true;
        if (!localization.diagnostics.empty()) {
            const abc::CatalogDiagnostic& diagnostic = localization.diagnostics.front();
            std::string detail = diagnostic.message;
            if (!diagnostic.path.empty()) detail += " path=" + diagnostic.path;
            ReportLocalizationFallback(plugin.service_context, std::move(detail));
        }
    }
    if (!plugin.capability_audit_logged) {
        for (const auto& audit : plugin.service_context.capabilities.Audits()) {
            if (audit.code == abc::PluginCapabilityAuditCode::UnknownCapability) {
                Log(
                    abi::kCORE_LOG_LEVEL_V1_WARNING,
                    "plugin capability audit: unknown capability: plugin=" +
                        plugin.view.id + " capability=" + audit.capability);
            } else {
                Log(
                    abi::kCORE_LOG_LEVEL_V1_WARNING,
                    "plugin capability audit: required service missing capability: plugin=" +
                        plugin.view.id + " service=" + audit.service +
                        " capability=" + audit.capability);
            }
        }
        plugin.capability_audit_logged = true;
    }
    plugin.service_context.core = {};
    plugin.service_context.core.struct_size = sizeof(abi::CoreServiceV1);
    plugin.service_context.core.service_version = abi::kCORE_SERVICE_V1_VERSION;
    plugin.service_context.core.user = &plugin.service_context;
    plugin.service_context.core.log = LogV1;
    plugin.service_context.core.read_memory = ReadV1;
    plugin.service_context.core.write_memory = WriteV1;
    plugin.service_context.core.plugin_directory = PluginDirectoryV1;
#if ABC_SDK_HAS_CORE_MEMORY_EXTENSIONS
    plugin.service_context.core.patch_memory = PatchMemoryV1;
    plugin.service_context.core.module_base = ModuleBaseV1;
    plugin.service_context.core.last_status = nullptr;
#endif
    plugin.service_context.plugin_state = {
        sizeof(abi::PluginStateServiceV1), abi::kPLUGIN_STATE_SERVICE_V1_VERSION,
        &plugin.service_context, PluginStateDirectoryV1};
    plugin.service_context.config = {
        sizeof(abi::ConfigServiceV1), abi::kCONFIG_SERVICE_V1_VERSION,
        &plugin.service_context,
        RegisterConfigSchemaV1, UnregisterConfigSchemaV1, ReadConfigV1, WriteConfigV1,
        MigrateConfigV1};
    plugin.service_context.storage = {
        sizeof(abi::StorageServiceV1), abi::kSTORAGE_SERVICE_V1_VERSION,
        &plugin.service_context, ReadStorageV1, WriteStorageV1, RemoveStorageV1};
    plugin.service_context.json = {
        sizeof(abi::JsonServiceV1), abi::kJSON_SERVICE_V1_VERSION,
        &plugin.service_context,
        JsonParseV1, JsonReleaseV1, JsonKindV1, JsonBooleanV1, JsonNumberV1,
        JsonStringV1, JsonArraySizeV1, JsonArrayItemV1, JsonObjectSizeV1,
        JsonObjectKeyAtV1, JsonObjectFindV1, JsonSerializeV1};
    plugin.service_context.profile = {
        sizeof(abi::ProfileServiceV1), abi::kPROFILE_SERVICE_V1_VERSION,
        &plugin.service_context, LoadProfileV1};
    plugin.service_context.runtime_info = {
        sizeof(abi::RuntimeInfoServiceV1), abi::kRUNTIME_INFO_SERVICE_V1_VERSION,
        &plugin.service_context, RuntimeInfoV1, RuntimeVersionV1};
    plugin.service_context.localization = {
        sizeof(abi::LocalizationServiceV1), abi::kLOCALIZATION_SERVICE_V1_VERSION,
        &plugin.service_context, LocaleV1, TranslateV1};
    plugin.service_context.diagnostics = {
        sizeof(abi::DiagnosticsServiceV1), abi::kDIAGNOSTICS_SERVICE_V1_VERSION,
        &plugin.service_context,
        RegisterSelfTestV1, UnregisterSelfTestV1, RunSelfTestV1, DiagnosticsSnapshotV1};
    plugin.service_context.scheduler = {
        sizeof(abi::SchedulerServiceV1), abi::kSCHEDULER_SERVICE_V1_VERSION,
        &plugin.service_context, ScheduleV1, CancelTaskV1};
    plugin.service_context.game_lifecycle = {
        sizeof(abi::GameLifecycleServiceV1), abi::kGAME_LIFECYCLE_SERVICE_V1_VERSION,
        &plugin.service_context, RegisterGameStopCleanupV1, UnregisterGameStopCleanupV1};
    plugin.service_context.ipc_service = {
        sizeof(abi::IpcServiceV1), abi::kIPC_SERVICE_V1_VERSION,
        &plugin.service_context, RegisterIpcEndpointV1, UnregisterIpcEndpointV1,
        InvokeIpcV1, InvokeIpcAsyncV1, CancelIpcV1, SubscribeIpcV1,
        UnsubscribeIpcV1, PublishIpcV1};
    plugin.service_context.commands = {
        sizeof(abi::CommandsServiceV1), abi::kCOMMANDS_SERVICE_V1_VERSION,
        &plugin.service_context, RegisterCommandV1, UnregisterCommandV1, InvokeCommandV1};
    plugin.service_context.websocket = {
        sizeof(abi::WebSocketServiceV1), abi::kWEBSOCKET_SERVICE_V1_VERSION,
        &plugin.service_context, PublishWebSocketTextV1, WebSocketInfoV1, SetWebSocketPortV1};
    plugin.service_context.web = {
        sizeof(abi::WebServiceV1), abi::kWEB_SERVICE_V1_VERSION,
        &plugin.service_context, RegisterWebV1, UnregisterWebV1, WebUrlV1};
    plugin.service_context.notifications = {
        sizeof(abi::NotificationsServiceV1), abi::kNOTIFICATIONS_SERVICE_V1_VERSION,
        &plugin.service_context, PostNotificationV1, DismissNotificationV1};
    plugin.service_context.signature = {
        sizeof(abi::SignatureServiceV1), abi::kSIGNATURE_SERVICE_V1_VERSION,
        &plugin.service_context, ResolveSignatureV1};
    plugin.service_context.signature_v2 = {
        sizeof(abi::SignatureServiceV2), abi::kSIGNATURE_SERVICE_V2_VERSION,
        &plugin.service_context, ResolveSignatureV1, ResolveSignatureLayoutV2};
    plugin.service_context.signature_v3 = {
        sizeof(abi::SignatureServiceV3), abi::kSIGNATURE_SERVICE_V3_VERSION,
        &plugin.service_context, ResolveSignatureV1, ResolveSignatureLayoutV2, ResolveSignaturesV3};
    plugin.service_context.hook = {
        sizeof(abi::HookServiceV1), abi::kHOOK_SERVICE_V1_VERSION,
        &plugin.service_context,
        CreateHookV1, ReleaseHookV1, BeginHookCallbackV1, EndHookCallbackV1};
    plugin.service_context.hook_v2 = {
        sizeof(abi::HookServiceV2), abi::kHOOK_SERVICE_V2_VERSION, &plugin.service_context,
        CreateHookV1, ReleaseHookV1, BeginHookCallbackV1, EndHookCallbackV1,
        CreateHookV2, EnableHookV2, DisableHookV2, HookStateV2, ReadHookOriginalBytesV2};
    plugin.service_context.patch = {
        sizeof(abi::PatchServiceV1), abi::kPATCH_SERVICE_V1_VERSION,
        &plugin.service_context, ApplyPatchV1, ReleasePatchV1};
    plugin.service_context.window = {
        sizeof(abi::WindowServiceV1), abi::kWINDOW_SERVICE_V1_VERSION,
        &plugin.service_context,
        RegisterWindowV1, ReleaseWindowV1, SetWindowOpenV1, ToggleWindowV1,
        WindowStateV1, BeginWindowV1, EndWindowV1};
    plugin.service_context.font = {
        sizeof(abi::FontServiceV1), abi::kFONT_SERVICE_V1_VERSION,
        &plugin.service_context, RequestFontV1, ReleaseFontV1, FontStateV1, PushFontV1, PopFontV1};
    plugin.service_context.texture = {
        sizeof(abi::TextureServiceV1), abi::kTEXTURE_SERVICE_V1_VERSION,
        &plugin.service_context,
        RequestTextureV1, ReleaseTextureV1, TextureStateV1, DrawTextureV1,
        DrawTextureOverlayV1};
#if ABC_SDK_HAS_GPU_TEXTURE
    plugin.service_context.gpu_texture = {
        sizeof(abi::GpuTextureServiceV1), abi::kGPU_TEXTURE_SERVICE_V1_VERSION,
        &plugin.service_context, RequestSharedGpuTextureV1, ReadGpuTextureV1, 4096, 4096};
#endif
    plugin.service_context.input_service = {
        sizeof(abi::InputServiceV1), abi::kINPUT_SERVICE_V1_VERSION,
        &plugin.service_context,
        InputSnapshotV1, WasPressedV1, RegisterHotkeyV1, ReleaseHotkeyV1, InputCaptureStateV1};
#if ABC_SDK_HAS_MCP && ABC_ENABLE_MCP
    plugin.service_context.mcp_service = {sizeof(abi::McpServiceV1),abi::kMCP_SERVICE_V1_VERSION,&plugin.service_context,RegisterMcpToolV1,ReleaseMcpToolV1,CompleteMcpToolV1,McpRequestActiveV1};
#endif
    plugin.service_context.ui = &plugin.ui_proxy;
    plugin.host_api = {
        sizeof(abi::HostApiV1), abi::kPLUGIN_API_V1_MAJOR, abi::kPLUGIN_API_V1_MINOR,
        &plugin.service_context,
        {sizeof(abi::AllocatorV1), 0, &plugin.service_context,
            AllocateV1, ReallocateV1, ReleaseV1},
        QueryServiceV1};
    plugin.ui_proxy_context.scope = plugin.scope;
    plugin.ui_proxy_context.plugin_id = plugin.view.id;
    plugin.ui_proxy_context.generation = plugin.view.generation;
    plugin.ui_proxy_context.ui_stack = &plugin.ui_stack;
    plugin.ui_proxy_context.service = ui_service_;
    plugin.ui_proxy = MakeUiProxy(&plugin.ui_proxy_context);
    plugin.service_context.extensions.clear();
    try {
        auto* context = &plugin.service_context;
        PluginExtensionOwner owner;
        owner.scope = plugin.scope;
        owner.capabilities = &context->capabilities;
        owner.platform = platform_services_.get();
        owner.hooks = platform_services_->Hooks();
        owner.plugin_id = plugin.view.id;
        owner.generation = plugin.view.generation;
        owner.package_directory = context->package_directory;
        owner.profile_package_directory = context->profile_package_directory;
        owner.is_valid = [context] { return ValidServiceContext(context); };
        owner.acquire_callback = [context] {
            return ValidServiceContext(context) ? AcquireServiceCallback(context) : PluginScope::CallbackLease{};
        };
        owner.invoke_callback = [scope = plugin.scope, generation = plugin.view.generation](
            LogThreadDomain domain, bool lifecycle, const std::function<void()>& callback) {
            const ScopedLogThreadDomain thread_domain(domain);
            const ScopedPluginCallback callback_scope(scope, generation, lifecycle);
            callback();
        };
        owner.log = [context](std::uint32_t level, std::string message) {
            if (ValidServiceContext(context)) context->manager->LogPlugin(
                static_cast<abi::CoreLogLevelV1>(level), std::move(message), context->plugin_id, context->generation);
        };
        owner.state_io_forbidden = [] { return IsSynchronousStateIoForbidden(); };
        owner.thread_domain = [] { return g_log_thread_domain.Get(); };
        for (const auto& extension : host_options_.extensions) {
            auto extension_context = extension->CreatePluginContext(owner);
            context->extensions.push_back({extension, std::move(extension_context)});
        }
    } catch (...) {
        plugin.view.status_reason = "plugin service extension context creation failed";
        static_cast<void>(RollbackActivation(plugin));
        return false;
    }
    g_loading_plugin_id.Get() = plugin.view.id;
    g_loading_package_directory.Get() = plugin.view.package_directory;
    abi::StatusV1 load_status = StatusV1(abi::kSTATUS_V1_FAILED);
    {
        auto callback = plugin.scope->AcquireCallback(plugin.view.generation);
        if (callback) {
            ScopedPluginCallback callback_scope(plugin.scope, plugin.view.generation, false);
            RunPluginLoadStep([&] {
                try {
                    load_status = plugin.descriptor_v1.on_load(
                        &plugin.host_api, &plugin.plugin_context);
                } catch (...) {
                    Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
                        "exception while loading ABI v1 plugin " + plugin.view.id);
                }
            });
        } else {
            Log(abi::kCORE_LOG_LEVEL_V1_ERROR, "plugin scope rejected ABI v1 load: " + plugin.view.id);
        }
    }
    g_loading_plugin_id.Get().clear();
    g_loading_package_directory.Get().clear();
    if (load_status.code != abi::kSTATUS_V1_OK) {
        const std::string detail = StatusMessage("on_load", load_status);
        plugin.view.status_reason = detail;
        if (!RollbackActivation(plugin)) return false;
        if (load_status.code == abi::kSTATUS_V1_UNAVAILABLE) {
            plugin.activation_wait = ActivationWait::Service;
            if (plugin.waiting_detail != detail) {
                plugin.waiting_detail = detail;
                Log(abi::kCORE_LOG_LEVEL_V1_INFO,
                    "ABI v1 plugin waiting for service: " + plugin.view.id);
            }
            return true;
        }
        plugin.activation_wait = ActivationWait::None;
        Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
            "ABI v1 plugin rejected activation: plugin=" + plugin.view.id +
                " " + detail);
        return false;
    }
    plugin.loaded = true;
    if (plugin.descriptor_v1.on_start != nullptr) {
        abi::StatusV1 start_status = StatusV1(abi::kSTATUS_V1_FAILED);
        {
            auto callback = plugin.scope->AcquireCallback(plugin.view.generation);
            if (callback) {
                ScopedPluginCallback callback_scope(plugin.scope, plugin.view.generation, false);
                RunPluginLoadStep([&] {
                    try { start_status = plugin.descriptor_v1.on_start(plugin.plugin_context); }
                    catch (...) {
                        Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
                            "exception while starting ABI v1 plugin " + plugin.view.id);
                    }
                });
            }
        }
        if (start_status.code != abi::kSTATUS_V1_OK) {
            const std::string detail = StatusMessage("on_start", start_status);
            plugin.view.status_reason = detail;
            if (!RollbackActivation(plugin)) return false;
            if (start_status.code == abi::kSTATUS_V1_UNAVAILABLE) {
                plugin.activation_wait = ActivationWait::Service;
                if (plugin.waiting_detail != detail) {
                    plugin.waiting_detail = detail;
                    Log(abi::kCORE_LOG_LEVEL_V1_INFO,
                        "ABI v1 plugin waiting for service: " + plugin.view.id);
                }
                return true;
            }
            plugin.activation_wait = ActivationWait::None;
            Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
                "ABI v1 plugin rejected activation: plugin=" + plugin.view.id +
                    " " + detail);
            return false;
        }
    }
    plugin.activation_wait = ActivationWait::None;
    plugin.waiting_detail.clear();
    plugin.view.status_reason.clear();
    plugin.started = true;
    ReconcileWindowVisibility(plugin);
    if (usage_observer_) {
        // Preserve brief activations even if disabled before maintenance. Repeated
        // toggles replace one entry; they never enqueue one dispatcher task each.
        try {
            if (pending_usage_.size() < 256 || pending_usage_.contains(plugin.view.id))
                pending_usage_.insert_or_assign(plugin.view.id, std::chrono::system_clock::now());
        } catch (...) {}
    }
    Log(abi::kCORE_LOG_LEVEL_V1_INFO, "ABI v1 plugin started: " + plugin.view.id);
    return true;
}

bool PluginManager::RevokeExtensions(LoadedPlugin& plugin,
    const std::chrono::steady_clock::time_point deadline,
    const PluginExtensionRevokePhase phase) noexcept {
    bool revoked = true;
    // Keep every context through on_unload and module release. A failed revoke
    // retains the whole generation, including extension-owned callback state.
    for (const auto& binding : plugin.service_context.extensions) {
        try {
            if (!binding.extension->RevokeScope(binding.context.get(), deadline, phase))
                revoked = false;
        } catch (...) { revoked = false; }
    }
    return revoked;
}

bool PluginManager::RollbackActivation(LoadedPlugin& plugin) {
    const auto deadline = StopDeadlineAfter(kEnablementStopTimeout);
    const auto& scope = plugin.scope;
    scope->FreezeCallbackSources();
    if (queued_callback_canceller_) {
        RunPluginLoadStep([&] {
            try { queued_callback_canceller_(plugin.view.id, plugin.view.generation); } catch (...) {}
        });
    }
    bool drained{};
    const auto quarantine = [&](const char* reason, bool timed_out = false) {
        const auto in_flight = scope->InFlightCallbacks();
        const auto resources = scope->Resources().size();
        {
            std::scoped_lock lock(stop_diagnostics_mutex_);
            stop_diagnostics_.push_back({plugin.view.id, plugin.view.generation, drained,
                timed_out || StopRemaining(deadline) == std::chrono::milliseconds::zero(),
                in_flight, resources, reason});
        }
        plugin.activation_rollback_failed = true;
        plugin.activation_wait = ActivationWait::None;
        plugin.faulted = true;
        plugin.view.status_reason = reason;
        Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
            "plugin activation rollback failed: " + plugin.view.id + " " + reason);
        return false;
    };
    bool extensions_revoked{};
    RunPluginLoadStep([&] { extensions_revoked = RevokeExtensions(
        plugin, deadline, PluginExtensionRevokePhase::PreStop); });
    bool revoked = platform_services_ == nullptr;
    RunPluginLoadStep([&] {
        if (platform_services_) revoked = platform_services_->RevokeScope(
            ScopedPlatformOwner(plugin.service_context), deadline,
            abc::ScopedPlatformRevokePhase::PreStop);
    });
    if (!extensions_revoked) return quarantine("extension revocation failed during activation rollback");
    if (!revoked) return quarantine("platform hook revocation failed during activation rollback");
    RunPluginLoadStep([&] { drained = scope->BeginStop(StopRemaining(deadline)); });
    if (!drained) return quarantine("callback barrier timed out during activation rollback");
    const auto cleanup = RunGameStopCleanups(plugin, deadline);
    if (cleanup.code != abi::kSTATUS_V1_OK) {
        return quarantine("game cleanup failed during activation rollback", cleanup.code == abi::kSTATUS_V1_TIMEOUT);
    }
    RunPluginLoadStep([&] { extensions_revoked = RevokeExtensions(
        plugin, deadline, PluginExtensionRevokePhase::Final); });
    RunPluginLoadStep([&] {
        revoked = platform_services_ == nullptr || platform_services_->RevokeScope(
            ScopedPlatformOwner(plugin.service_context), deadline);
    });
    if (!extensions_revoked) return quarantine("extension final revocation failed during activation rollback");
    if (!revoked) return quarantine("platform revocation failed during activation rollback");
    static_cast<void>(scope->RevokeAll());
    bool quiesced{};
    RunPluginLoadStep([&] { quiesced = QuiescePluginModule(plugin.module, deadline); });
    if (!quiesced) return quarantine("plugin callback frames did not quiesce during activation rollback");
    // The ABI promises no on_unload after an unsuccessful on_load.
    if (plugin.loaded) {
        bool unloaded{};
        {
            auto lease = scope->AcquireLifecycleLease(plugin.view.generation);
            if (!lease) return quarantine("lifecycle lease unavailable during activation rollback");
            ScopedPluginCallback callback_scope(scope, plugin.view.generation, true);
            RunPluginLoadStep([&] {
                try {
                    plugin.descriptor_v1.on_unload(plugin.plugin_context);
                    unloaded = true;
                } catch (...) {}
            });
        }
        if (!unloaded) return quarantine("on_unload raised an exception during activation rollback");
    }
    plugin.loaded = false;
    plugin.started = false;
    RunPluginLoadStep([&] { quiesced = QuiescePluginModule(plugin.module, deadline); });
    if (!quiesced) return quarantine("plugin image threads did not quiesce after activation rollback");
    plugin.plugin_context = nullptr;
    return true;
}

void PluginManager::QuarantineActivation(
    std::unique_ptr<LoadedPlugin> plugin, std::string reason) {
    plugin->activation_rollback_failed = true;
    plugin->activation_wait = ActivationWait::None;
    plugin->faulted = true;
    plugin->view.state = "quarantined";
    plugin->view.status_reason = std::move(reason);
    Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
        "plugin quarantined after activation failure: " + plugin->view.id +
            " " + plugin->view.status_reason);
    quarantined_plugins_.push_back(std::move(plugin));
    plugins_generation_.fetch_add(1, std::memory_order_release);
}

abi::StatusV1 PluginManager::RunGameStopCleanups(
    LoadedPlugin& plugin, const std::chrono::steady_clock::time_point deadline) {
    if (!platform_services_) return StatusV1(abi::kSTATUS_V1_OK);
    auto cleanups = platform_services_->GameStopCleanups(ScopedPlatformOwner(plugin.service_context));
    if (cleanups.empty()) return StatusV1(abi::kSTATUS_V1_OK);
    if (!game_stop_invoker_) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "game cleanup dispatcher is unavailable");
    auto result = std::make_shared<abi::StatusV1>(StatusV1(abi::kSTATUS_V1_FAILED));
    auto operation = [cleanups = std::move(cleanups), result, deadline] {
        ScopedLogThreadDomain game_domain(abc::LogThreadDomain::Game);
        for (const auto& cleanup : cleanups) {
            if (StopRemaining(deadline) == std::chrono::milliseconds::zero()) {
                *result = StatusV1(abi::kSTATUS_V1_TIMEOUT, "game cleanup deadline exceeded");
                return;
            }
            auto lease = cleanup.scope->AcquireLifecycleLease(cleanup.scope->Generation());
            if (!lease) {
                *result = StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "game cleanup lifecycle lease is unavailable");
                return;
            }
            ScopedPluginCallback callback_scope(cleanup.scope, cleanup.scope->Generation(), true);
            try { *result = cleanup.callback(cleanup.callback_user); }
            catch (...) { *result = StatusV1(abi::kSTATUS_V1_FAILED, "game cleanup raised an exception"); }
            if (result->code != abi::kSTATUS_V1_OK) return;
        }
    };
    std::uint32_t invoked{ERROR_UNHANDLED_EXCEPTION};
    // Game ingress borrows the same execution gate; release it for the bounded
    // invocation while lifecycle admission remains closed to competing mutation.
    RunPluginLoadStep([&] {
        try {
            invoked = game_stop_invoker_(std::move(operation), StopRemaining(deadline));
        } catch (...) {
            invoked = ERROR_UNHANDLED_EXCEPTION;
        }
    });
    if (invoked == ERROR_TIMEOUT) return StatusV1(abi::kSTATUS_V1_TIMEOUT, "game cleanup timed out");
    if (invoked != ERROR_SUCCESS) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "game cleanup dispatcher refused invocation");
    return *result;
}

bool PluginManager::LoadBinary(
    const std::filesystem::path& source,
    const std::filesystem::path& binary,
    const std::filesystem::path& package_directory,
    abc::PluginShadowGeneration shadow_generation, ActivationFailure* failure) {
    const auto discard_shadow = [&] {
        RunPluginLoadStep([&] { shadow_store_->Retire(shadow_generation); });
    };
    if (failure) *failure = {};
    const auto reject = [&](std::string message) {
        if (failure) {
            if (!failure->message.empty()) failure->message.append("; ");
            failure->message.append(message);
        }
        Log(abi::kCORE_LOG_LEVEL_V1_ERROR, std::move(message));
    };

    std::string provider_reason;
    if (!CheckProviders(shadow_generation.manifest, provider_reason)) {
        if (failure) failure->dependency_blocked = true;
        reject(std::move(provider_reason));
        discard_shadow();
        return false;
    }
    const std::uint64_t generation = next_plugin_generation_++;
    const auto manifest_version = shadow_generation.manifest.version.ToString();
    if (host_options_.load_policy) {
        auto error = host_options_.load_policy(shadow_generation.manifest.id, manifest_version);
        if (!error.empty()) {
            reject(std::move(error));
            discard_shadow();
            return false;
        }
    }
    const abc::PluginCapabilityGrant grant =
        abc::ResolvePluginCapabilityGrant(&shadow_generation.manifest, capability_policy_);
    if (!grant.IsEnforceable()) {
        for (const auto& audit : grant.Audits()) {
            const char* code = audit.code ==
                    abc::PluginCapabilityAuditCode::UnknownCapability
                ? "unknown-capability"
                : audit.code ==
                        abc::PluginCapabilityAuditCode::RequiredServiceMissingCapability
                    ? "required-service-capability-missing"
                    : "required-service-mapping-missing";
            reject("plugin manifest capability denied: plugin=" +
                    shadow_generation.plugin_id + " code=" + code +
                    " service=" + audit.service +
                    " capability=" + audit.capability);
        }
        discard_shadow();
        return false;
    }

    abc::PluginNativeDependencyPreflightResult dependency_preflight;
    RunPluginLoadStep([&] {
        dependency_preflight = abc::PreflightPluginNativeDependencies(binary, {host_options_.manual_mapping,
#if defined(ABC_ENABLE_ASAN) && ABC_ENABLE_ASAN
            true
#else
            false
#endif
        });
    });
    if (!dependency_preflight.Ok()) {
        for (const auto& diagnostic : dependency_preflight.diagnostics) {
            std::string message = "plugin native dependency denied: package=" +
                Utf8(package_directory) + " module=" +
                Utf8(std::filesystem::path(diagnostic.module_name)) + " code=" +
                std::string(abc::PluginNativeDependencyDiagnosticCodeName(diagnostic.code)) +
                " requester=" + Utf8(diagnostic.requester) +
                " detail=" + diagnostic.message;
            if (!diagnostic.expected_path.empty()) {
                message += " expected=" + Utf8(diagnostic.expected_path);
            }
            if (!diagnostic.loaded_path.empty()) {
                message += " loaded=" + Utf8(diagnostic.loaded_path);
            }
            reject(std::move(message));
        }
        discard_shadow();
        return false;
    }

    PluginModuleLoadResult loaded_module;
    RunPluginLoadStep([&] {
        loaded_module = host_options_.module_loader->Load(binary);
    });
    if (!loaded_module.Ok()) {
        reject("load failed for " + Utf8(source) + ": " + loaded_module.error +
                " code=" + std::to_string(loaded_module.win32_error));
        discard_shadow();
        return false;
    }
    auto module = std::move(loaded_module.module);
    const auto unload_module = [&](std::unique_ptr<LoadedPlugin> rejected = {}) {
        const bool rollback_failed = rejected && rejected->activation_rollback_failed;
        auto& candidate = rejected ? rejected->module : module;
        bool quiesced{};
        bool timed_out{};
        if (!rollback_failed) {
            const auto deadline = StopDeadlineAfter(kEnablementStopTimeout);
            RunPluginLoadStep([&] {
                quiesced = QuiescePluginModule(candidate, deadline) && candidate->Unload(deadline);
                timed_out = !quiesced && StopRemaining(deadline) == std::chrono::milliseconds::zero();
            });
        }
        if (quiesced) {
            if (rejected) RunPluginLoadStep([&] { shadow_store_->Retire(rejected->shadow_generation); });
            else discard_shadow();
            return;
        }
        // Even an entry-point rejection can leave a thread or return frame in
        // the image. Keep its package and ownership record until process exit.
        if (!rejected) {
            rejected = std::make_unique<LoadedPlugin>();
            rejected->module = std::move(module);
            rejected->view.id = shadow_generation.plugin_id;
            rejected->view.name = shadow_generation.plugin_id;
            rejected->view.source = source;
            rejected->view.package_directory = package_directory;
            rejected->view.generation = generation;
            rejected->shadow = binary;
            rejected->shadow_generation = std::move(shadow_generation);
        }
        const std::string reason = rollback_failed
            ? rejected->view.status_reason
            : "rejected plugin image threads did not quiesce";
        if (!rollback_failed) {
            std::scoped_lock lock(stop_diagnostics_mutex_);
            stop_diagnostics_.push_back({rejected->view.id, generation, true, timed_out, 0, 0, reason});
        }
        QuarantineActivation(std::move(rejected), reason);
    };
    const auto entry_v1 = reinterpret_cast<abi::PluginEntryV1Fn>(
        module->ExportAddress(abi::kPLUGIN_V1_ENTRY_NAME));
    if (entry_v1 != nullptr) {
        abi::PluginDescriptorV1 descriptor{};
        descriptor.struct_size = sizeof(descriptor);
        descriptor.api_major = static_cast<std::uint16_t>(abi::kPLUGIN_API_V1_MAJOR);
        descriptor.api_minor = static_cast<std::uint16_t>(abi::kPLUGIN_API_V1_MINOR);
        abi::StatusV1 entry_status = StatusV1(abi::kSTATUS_V1_FAILED);
        RunPluginLoadStep([&] {
            try { entry_status = entry_v1(&descriptor); } catch (...) {
                reject("exception in ABI v1 plugin entry: " + Utf8(source));
            }
        });
#if ABC_SDK_HAS_PLUGIN_OVERLAY
        constexpr std::size_t overlay_field_size =
            offsetof(abi::PluginDescriptorV1, on_overlay) +
            sizeof(descriptor.on_overlay);
        const bool has_overlay_callback =
            descriptor.struct_size >= overlay_field_size &&
            descriptor.on_overlay != nullptr;
#else
        const bool has_overlay_callback = false;
#endif
        constexpr std::size_t minimum_size = offsetof(abi::PluginDescriptorV1, on_draw) +
            sizeof(descriptor.on_draw);
        const bool valid = entry_status.code == abi::kSTATUS_V1_OK &&
            descriptor.struct_size >= minimum_size &&
            descriptor.api_major == abi::kPLUGIN_API_V1_MAJOR &&
            descriptor.api_minor <= abi::kPLUGIN_API_V1_MINOR &&
            descriptor.id.data != nullptr && descriptor.id.size != 0 &&
            descriptor.name.data != nullptr && descriptor.name.size != 0 &&
            descriptor.version.data != nullptr && descriptor.version.size != 0 &&
            descriptor.on_load != nullptr && descriptor.on_unload != nullptr;
        if (!valid) {
            reject("invalid ABI v1 plugin metadata: " + Utf8(source) +
                    " entry_code=" + std::to_string(entry_status.code) +
                    " struct_size=" + std::to_string(descriptor.struct_size) +
                    " api=" + std::to_string(descriptor.api_major) + "." +
                    std::to_string(descriptor.api_minor));
            unload_module();
            return false;
        }
        auto copy_view = [](abi::StringViewV1 value) {
            return value.data == nullptr ? std::string{} : std::string(value.data, value.size);
        };
        auto plugin = std::make_unique<LoadedPlugin>();
        plugin->descriptor_v1 = descriptor;
        plugin->view.id = copy_view(descriptor.id);
        plugin->view.name = copy_view(descriptor.name);
        plugin->view.author = copy_view(descriptor.author);
        plugin->view.version = copy_view(descriptor.version);
        plugin->view.source = source;
        plugin->view.package_directory = package_directory;
        plugin->view.visibility_control = descriptor.on_draw != nullptr;
        plugin->view.generation = generation;
        if (plugin->view.id != shadow_generation.plugin_id) {
            reject("plugin identity mismatch: manifest=" + shadow_generation.plugin_id +
                    " descriptor=" + plugin->view.id);
            unload_module();
            return false;
        }
        if (host_options_.load_policy) {
            auto error = host_options_.load_policy(plugin->view.id, plugin->view.version);
            if (!error.empty()) {
                reject(std::move(error));
                unload_module();
                return false;
            }
        }
        if (plugin->view.version != manifest_version) {
            reject("plugin version mismatch between manifest and DLL descriptor");
            unload_module();
            return false;
        }
        plugin->module = std::move(module);
        plugin->scope = std::make_shared<abc::PluginScope>(
            lifecycle_ledger_, plugin->view.id, plugin->view.generation);
        static_cast<void>(plugin->scope->Register(
            abc::PluginResourceKind::Task, "plugin.update"));
        if (plugin->view.visibility_control) {
            static_cast<void>(plugin->scope->Register(
                abc::PluginResourceKind::Ui, "plugin.draw"));
        }
        if (has_overlay_callback) {
            static_cast<void>(plugin->scope->Register(
                abc::PluginResourceKind::Ui, "plugin.overlay"));
        }
        plugin->ui_proxy_context.service = ui_service_;
        plugin->ui_proxy_context.ui_stack = &plugin->ui_stack;
        plugin->ui_proxy_context.scope = plugin->scope;
        plugin->ui_proxy_context.plugin_id = plugin->view.id;
        plugin->ui_proxy_context.generation = plugin->view.generation;
        plugin->ui_proxy = MakeUiProxy(&plugin->ui_proxy_context);
        plugin->shadow = binary;
        plugin->shadow_generation = std::move(shadow_generation);
        if (std::any_of(plugins_.begin(), plugins_.end(), [&](const auto& loaded) {
                return loaded->view.id == plugin->view.id;
        }) || std::any_of(quarantined_plugins_.begin(), quarantined_plugins_.end(),
                [&](const auto& loaded) { return loaded->view.id == plugin->view.id; })) {
            reject("duplicate plugin id: " + plugin->view.id);
            static_cast<void>(plugin->scope->RevokeAll());
            unload_module(std::move(plugin));
            return false;
        }
        if (!provider_reason.empty()) {
            // No callbacks or dispatcher registration until the last required
            // provider is ready. Activate recreates a frozen scope on retry.
            plugin->activation_wait = ActivationWait::Dependency;
            plugin->view.status_reason = std::move(provider_reason);
            static_cast<void>(plugin->scope->BeginStop(std::chrono::milliseconds::zero()));
            static_cast<void>(plugin->scope->RevokeAll());
        } else if (!Activate(*plugin)) {
            reject("ABI v1 plugin rejected activation: " + plugin->view.id +
                (plugin->view.status_reason.empty() ? std::string{} : " " + plugin->view.status_reason));
            unload_module(std::move(plugin));
            return false;
        }
        Log(abi::kCORE_LOG_LEVEL_V1_INFO,
            "loaded ABI v1 " + plugin->view.name + " " + plugin->view.version);
        plugins_.push_back(std::move(plugin));
        plugins_generation_.fetch_add(1, std::memory_order_release);
        return true;
    }
    reject("plugin does not export the current ABI entry: " + Utf8(source));
    unload_module();
    return false;
}

void PluginManager::PublishInactive(
    const abc::PluginCatalogEntry& entry, std::string state, std::string reason) {
    if (!entry.manifest) return;
    if (std::any_of(quarantined_plugins_.begin(), quarantined_plugins_.end(),
            [&](const auto& plugin) { return plugin->view.id == entry.Id(); })) {
        disabled_plugins_.erase(entry.manifest->id);
        return;
    }
    // There is no live generation left for a deferred publication to upgrade.
    if (state == "disabled" && !deferred_package_changes_.empty()) {
        std::erase(deferred_package_changes_, Utf8(entry.package_root.filename()));
    }
    PluginView view;
    view.id = entry.manifest->id;
    view.name = entry.manifest->name;
    view.author = entry.manifest->author;
    view.version = entry.manifest->version.ToString();
    view.source = entry.entry_file;
    view.package_directory = entry.package_root;
    view.visible = false;
    view.enabled = false;
    view.state = std::move(state);
    view.status_reason = std::move(reason);
    disabled_plugins_[view.id] = std::move(view);
}

namespace {
// A new or returning package has no live generation to hold a retry timer.
// Keep its name with deferred publications until the writer closes, even if
// the close itself does not signal the directory watcher.
void DeferNewPublication(std::vector<std::string>& deferred,
    std::atomic<std::uint64_t>& deadline, const std::string& name) {
    if (std::ranges::find(deferred, name) == deferred.end()) deferred.push_back(name);
    deadline.store((std::min)(deadline.load(std::memory_order_relaxed),
        GetTickCount64() + kPublicationRetryMs), std::memory_order_release);
}

bool HasGeneration(const auto& plugins, const std::string& name) {
    return std::ranges::any_of(plugins, [&](const auto& plugin) {
        return Utf8(plugin->view.package_directory.filename()) == name;
    });
}
// Recompute the normal deadline when consuming an immediate wake, including
// when a catalog callback fails before the maintenance pass can finish.
std::uint64_t MaintenanceDeadline(const auto& plugins, const auto& deferred, std::uint64_t due) {
    const auto now = GetTickCount64();
    std::uint64_t next = now + 5000;
    if (std::ranges::any_of(deferred, [&](const auto& name) {
            return !HasGeneration(plugins, name);
        })) {
        next = due > now ? due : now + kPublicationRetryMs;
    }
    for (const auto& plugin : plugins) {
        if (plugin->publication_retry_ms) next = (std::min)(next, plugin->publication_retry_ms);
    }
    return next;
}

bool ConsumeEnablementWake(std::atomic_bool& pending, std::atomic<std::uint64_t>& deadline,
    const auto& plugins, const auto& deferred) {
    if (!pending.exchange(false, std::memory_order_acq_rel)) return false;
    std::uint64_t immediate{};
    deadline.compare_exchange_strong(immediate, MaintenanceDeadline(plugins, deferred, 0),
        std::memory_order_release);
    return true;
}
}  // namespace

void PluginManager::LoadAll() {
    RefreshCatalog(false);
}

void PluginManager::ReloadAll() {
    RefreshCatalog(true);
}

void PluginManager::RefreshCatalog(const bool reload) {
    deferred_package_changes_.clear();
    abc::PluginCatalogSnapshot catalog;
    RunPluginLoadStep([&] {
        // Joining the watcher can wait for an entire package scan.
        file_watcher_.Stop();
        enablement_file_watcher_.Stop();
        std::error_code error;
        std::filesystem::create_directories(plugin_directory_, error);
        // Observe edits made during staging and callbacks. An already-applied
        // notification from the stopped watcher is covered by the fresh read.
        ConsumeEnablementWake(pending_enablement_reload_, next_periodic_maintenance_ms_,
            plugins_, deferred_package_changes_);
        if (!file_watcher_.StartQueued()) {
            Log(abi::kCORE_LOG_LEVEL_V1_WARNING, "plugin file watcher failed to start");
        }
        // Load() recreates a missing document. Its directory must already
        // exist when registering for edits during discovery and activation.
        std::filesystem::create_directories(root_ / L"config", error);
        if (!enablement_file_watcher_.Start([this] { QueueEnablementReload(); })) {
            Log(abi::kCORE_LOG_LEVEL_V1_WARNING, "plugin enablement file watcher failed to start");
        }
        catalog = catalog_reader_.Read(plugin_directory_, host_options_.load_policy);
        std::string state_error;
        if (!LoadPublishedEnablement(root_, enablement_store_, pending_enablement_reload_,
                next_periodic_maintenance_ms_, state_error) &&
            !state_error.empty()) {
            Log(abi::kCORE_LOG_LEVEL_V1_ERROR, "plugin enablement reload failed: " + state_error);
        }
    });
    for (const abc::PluginCatalogEntry& entry : catalog.Entries()) {
        if (entry.LoadCandidate()) continue;
        const std::string id = entry.manifest ? entry.manifest->id : Utf8(entry.package_root.filename());
        for (const abc::PluginCatalogIssue& issue : entry.issues) {
            Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
                "catalog rejected " + id + " [" + issue.code + "] " + issue.message);
        }
    }
    bool loaded{};
    if (reload && !plugins_.empty()) {
        // Full discovery drops stale inactive rows just as a cold load does.
        // Only live generations need protection during a partial publication.
        std::erase_if(disabled_plugins_, [&](const auto& item) { return !catalog.Find(item.first); });
        // Validate the same catalog as a single-package reload before stopping
        // live generations. Include removed directories as well as new packages.
        std::vector<std::string> packages;
        packages.reserve(catalog.Entries().size() + plugins_.size() + disabled_plugins_.size());
        for (const auto& entry : catalog.Entries()) packages.push_back(Utf8(entry.package_root.filename()));
        for (const auto& plugin : plugins_) packages.push_back(Utf8(plugin->view.package_directory.filename()));
        for (const auto& [id, view] : disabled_plugins_) packages.push_back(Utf8(view.package_directory.filename()));
        std::sort(packages.begin(), packages.end());
        packages.erase(std::unique(packages.begin(), packages.end()), packages.end());
        {
            std::scoped_lock lock(stop_diagnostics_mutex_);
            std::erase_if(stop_diagnostics_, [](const auto& entry) { return entry.reason.empty(); });
        }
        loaded = ApplyPackageChanges(catalog, packages);
    } else {
        disabled_plugins_.clear();
        loaded = plugins_.empty() && quarantined_plugins_.empty()
            ? LoadInitialCatalog(catalog)
            : ReconcileEnablement(catalog);
    }
    if (!loaded) Log(abi::kCORE_LOG_LEVEL_V1_WARNING, "one or more plugin packages were not activated");
}

bool PluginManager::LoadInitialCatalog(const abc::PluginCatalogSnapshot& catalog) {
    abc::PluginDependencyPlan plan;
    std::map<std::string, abc::PluginEnablementDecision, std::less<>> enablement;
    RunPluginLoadStep([&] {
        plan = abc::ResolvePluginDependencies(catalog);
        enablement = enablement_store_.Resolve(catalog);
    });
    bool loaded = true;
    for (const abc::PluginDependencyNode& node : plan.nodes) {
        if (node.state == abc::PluginDependencyState::Ready) continue;
        if (const auto* entry = catalog.Find(node.id)) {
            const auto decision = enablement.find(node.id);
            if (decision != enablement.end() && !decision->second.enabled) {
                PublishInactive(*entry, "disabled", decision->second.reason);
            } else {
                PublishInactive(*entry, "dependency-blocked",
                    node.diagnostics.empty() ? "dependency plan is blocked" : node.diagnostics.front());
                loaded = false;
            }
        }
        for (const std::string& diagnostic : node.diagnostics) {
            Log(abi::kCORE_LOG_LEVEL_V1_ERROR, "dependency blocked " + node.id + ": " + diagnostic);
        }
    }
    std::vector<const abc::PluginCatalogEntry*> candidates;
    for (const std::string& id : plan.load_order) {
        const abc::PluginCatalogEntry* entry = catalog.Find(id);
        const auto decision = enablement.find(id);
        if (entry != nullptr && decision != enablement.end() && !decision->second.enabled) {
            PublishInactive(*entry, "disabled", decision->second.reason);
            continue;
        }
        if (entry != nullptr) candidates.push_back(entry);
        else loaded = false;
    }
    if (plan.load_order.empty()) {
        Log(abi::kCORE_LOG_LEVEL_V1_INFO, "plugin directory is ready: " + Utf8(plugin_directory_));
    }
    // An exclusively held manifest is absent from load_order. Closing its
    // handle need not produce a directory notification.
    for (const auto& entry : catalog.Entries()) {
        if (entry.LoadCandidate() || entry.issues.empty() || entry.issues.front().code != "manifest-read") continue;
        bool busy{};
        RunPluginLoadStep([&] { busy = detail::PluginPublicationBusy(entry.package_root); });
        if (busy) DeferNewPublication(deferred_package_changes_, next_periodic_maintenance_ms_,
            Utf8(entry.package_root.filename()));
    }
    return LoadCandidates(candidates) && loaded;
}

bool PluginManager::LoadCandidates(const std::vector<const abc::PluginCatalogEntry*>& candidates,
    const std::unordered_map<std::string, std::filesystem::path>& restored_sources) {
    bool loaded = true;
    // Restart a rolled-back consumer from its working package, including the
    // original resources. Keep that package intact until the group commits.
    // The dependency plan can bring in a package that was not in the
    // notification. Check every actual staging source, including those added
    // by a simultaneous configuration edit. Never probe a retained shadow.
    using StageResult = std::optional<abc::PluginShadowResult>;
    const auto stage = [&](const abc::PluginCatalogEntry& entry) -> StageResult {
        const auto old = restored_sources.find(entry.manifest->id);
        if (old == restored_sources.end()) {
            if (detail::PluginPublicationBusy(entry.package_root)) return std::nullopt;
            return shadow_store_->Stage(entry);
        }
        auto source = entry;
        source.package_root = old->second;
        return shadow_store_->Stage(source);
    };
    // Package copies are independent. Keep DLL entry, host services and
    // dependency-ordered activation on Lifecycle, while staging later packages.
    constexpr std::size_t kParallelStages = 4;
    std::array<std::future<StageResult>, kParallelStages> stages;
    const auto launch = [&](std::size_t index) {
        stages[index % kParallelStages] = std::async(
            std::launch::async, [&stage, entry = candidates[index]] { return stage(*entry); });
    };
    if (candidates.size() > 1) {
        for (std::size_t i = 0; i < (std::min)(candidates.size(), kParallelStages); ++i) launch(i);
    }
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        StageResult staged;
        RunPluginLoadStep([&] {
            staged = candidates.size() == 1 ? stage(*candidates[i]) : stages[i % kParallelStages].get();
        });
        if (i + kParallelStages < candidates.size()) launch(i + kParallelStages);
        if (!staged) {
            DeferNewPublication(deferred_package_changes_, next_periodic_maintenance_ms_,
                Utf8(candidates[i]->package_root.filename()));
            // Keep the validated identity addressable for an immediate manual
            // retry, just as when enabling a package while it is being written.
            PublishInactive(*candidates[i], "dependency-blocked", "Plugin package is still being published");
            loaded = false;
            continue;
        }
        ActivationFailure failure;
        if (!LoadStagedCatalogEntry(*candidates[i], std::move(*staged), &failure)) {
            PublishInactive(*candidates[i], failure.dependency_blocked ? "dependency-blocked" : "faulted",
                std::move(failure.message));
            loaded = false;
        } else if (restored_sources.contains(candidates[i]->manifest->id)) {
            plugins_.back()->view.restored_after_failed_reload = true;
        }
    }
    return loaded;
}

bool PluginManager::Reload(std::string_view plugin_id) {
    const auto loaded = std::find_if(plugins_.begin(), plugins_.end(), [&](const auto& plugin) {
        return plugin->view.id == plugin_id;
    });
    std::filesystem::path package_directory;
    std::optional<abc::PluginCatalogSnapshot> returned;
    if (loaded != plugins_.end()) {
        package_directory = (*loaded)->view.package_directory;
    } else if (const auto disabled = disabled_plugins_.find(std::string(plugin_id));
               disabled != disabled_plugins_.end()) {
        package_directory = disabled->second.package_directory;
    } else {
        // A provider restart can remove the consumer row while its directory
        // is away. A manual retry can beat the watcher's settled notification.
        if (plugins_.empty() && disabled_plugins_.empty()) return false;
        RunPluginLoadStep([&] {
            returned = catalog_reader_.Read(plugin_directory_, host_options_.load_policy);
        });
        const auto* entry = returned->Find(plugin_id);
        if (!entry) return false;
        // A rejected rename must not replace the working generation by its
        // uncommitted ID. Only an unowned directory can reappear this way.
        const auto owns = [&](const auto& plugin) {
            return plugin->view.id == plugin_id || plugin->view.package_directory == entry->package_root;
        };
        if (std::ranges::any_of(plugins_, owns) || std::ranges::any_of(quarantined_plugins_, owns) ||
            std::ranges::any_of(disabled_plugins_, [&](const auto& item) {
                return item.second.package_directory == entry->package_root;
            })) return false;
        package_directory = entry->package_root;
    }
    const std::string package_name = Utf8(package_directory.filename());
    if (package_name.empty()) return false;
    std::vector<std::string> packages{package_name};
    std::vector<std::filesystem::path> publications{package_directory};
    std::erase(deferred_package_changes_, package_name);
    if (!deferred_package_changes_.empty()) {
        // Match the dependency group parked by ApplyPackageChanges. A repaired
        // provider can share a consumer with another pending provider. Find
        // those consumers in activation order, then walk back to their inputs.
        std::unordered_set<std::string> required{std::string(plugin_id)};
        for (const auto& plugin : plugins_) {
            const auto& manifest = plugin->shadow_generation.manifest;
            if (std::ranges::any_of(manifest.dependencies, [&](const auto& dep) {
                    return !dep.optional && required.contains(dep.id);
                })) required.insert(manifest.id);
        }
        for (auto i = plugins_.rbegin(); i != plugins_.rend(); ++i) {
            const auto& plugin = **i;
            if (!required.contains(plugin.view.id)) continue;
            for (const auto& dep : plugin.shadow_generation.manifest.dependencies) {
                if (!dep.optional) required.insert(dep.id);
            }
            const auto name = Utf8(plugin.view.package_directory.filename());
            if (std::erase(deferred_package_changes_, name)) {
                packages.push_back(name);
                publications.push_back(plugin.view.package_directory);
            }
        }
    }
    std::optional<abc::PluginEnablementStore> incoming;
    RunPluginLoadStep([&] {
        for (const auto& package : publications) file_watcher_.ResetPackageBaseline(package);
        if (returned) {
            ConsumeEnablementWake(pending_enablement_reload_, next_periodic_maintenance_ms_,
                plugins_, deferred_package_changes_);
            incoming = ReadEnablementChange();
        }
    });
    if (returned) {
        if (incoming) enablement_store_ = std::move(*incoming);
        if (!ApplyPackageChanges(*returned, packages, incoming.has_value())) return false;
    } else if (!ReloadPackages(packages)) return false;
    const auto views = PluginsSummary();
    return std::any_of(views.begin(), views.end(), [&](const auto& plugin) {
        return plugin.id == plugin_id;
    });
}

// A partial write or a rejected upgrade must not change the dependencies of
// the live generation. An explicit package retry still uses the new manifest.
std::optional<abc::PluginCatalogSnapshot> PluginManager::RunningCatalog(
    const abc::PluginCatalogSnapshot& catalog,
    const std::unordered_set<std::string>* changed_packages) const {
    std::optional<std::vector<abc::PluginCatalogEntry>> entries;
    const bool use_live = std::ranges::any_of(plugins_, [](const auto& plugin) {
        return plugin->UsesLiveManifest();
    });
    for (std::size_t i = 0; i < catalog.Entries().size(); ++i) {
        const auto& entry = catalog.Entries()[i];
        const bool incomplete = entry.status == abc::PluginCatalogStatus::InvalidManifest ||
            entry.status == abc::PluginCatalogStatus::InvalidPackage;
        if (!incomplete && (!use_live || !entry.LoadCandidate() ||
            (changed_packages && changed_packages->contains(Utf8(entry.package_root.filename()))))) continue;
        const auto active = std::find_if(plugins_.begin(), plugins_.end(), [&](const auto& plugin) {
            return (incomplete || plugin->UsesLiveManifest()) &&
                plugin->view.package_directory == entry.package_root;
        });
        if (active == plugins_.end()) continue;
        const auto* other = catalog.Find((*active)->view.id);
        if (other && other != &entry) continue;
        if (!entries) entries = catalog.Entries();
        auto& running = (*entries)[i];
        running.manifest = (*active)->shadow_generation.manifest;
        running.manifest_bytes = (*active)->shadow_generation.manifest_bytes;
        running.entry_file = (*active)->view.source;
        running.status = abc::PluginCatalogStatus::Valid;
        running.issues.clear();
    }
    // A switch can precede the directory watcher's settled notification. Use
    // the live dependency graph to retain unaffected owners and persist vetoes
    // for their consumers. Package notifications still handle actual removals.
    if (!changed_packages) {
        for (const auto& plugin : plugins_) {
            const auto& view = plugin->view;
            if (catalog.Find(view.id) || std::ranges::any_of(catalog.Entries(), [&](const auto& entry) {
                    return entry.package_root == view.package_directory || entry.Id() == view.id;
                })) continue;
            if (!entries) entries = catalog.Entries();
            auto& owner = entries->emplace_back();
            owner.package_root = view.package_directory;
            owner.manifest_file = owner.package_root / L"manifest.json";
            owner.entry_file = view.source;
            owner.manifest = plugin->shadow_generation.manifest;
            owner.manifest_bytes = plugin->shadow_generation.manifest_bytes;
            owner.status = abc::PluginCatalogStatus::Valid;
        }
    }
    if (!entries) return std::nullopt;
    return abc::PluginCatalogSnapshot(std::move(*entries));
}

bool PluginManager::SetEnabled(std::string_view plugin_id, bool enabled) {
    abc::PluginCatalogSnapshot catalog;
    std::string error;
    bool updated{};
    const abc::PluginCatalogEntry* replacement{};
    RunPluginLoadStep([&] {
        catalog = catalog_reader_.Read(plugin_directory_, host_options_.load_policy);
        // A switch naming the new ID explicitly retries a rejected rename.
        // Other switches must still resolve against the working generation.
        const auto* target = catalog.Find(plugin_id);
        if (target && std::ranges::any_of(plugins_, [&](const auto& plugin) {
                return plugin->UsesLiveManifest() &&
                    plugin->view.id != plugin_id && plugin->view.package_directory == target->package_root;
            })) replacement = target;
        const auto running = enabled || replacement ? std::nullopt : RunningCatalog(catalog);
        // Merge a user's last published edits, even during the watcher debounce.
        // Never overwrite an unreadable document with an old in-memory copy.
        auto pending = EnablementFor(root_);
        if (!pending.Load(&error)) return;
        updated = pending.SetPluginEnabled(running ? *running : catalog, plugin_id, enabled, &error);
        if (updated) enablement_store_ = std::move(pending);
    });
    if (!updated) {
        Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
            "plugin enablement update failed: id=" + std::string(plugin_id) +
                " enabled=" + (enabled ? "true" : "false") + " " + error);
        return false;
    }
    if (replacement) RunPluginLoadStep([&] {
        if (replacement->MatchesManifestFile(replacement->manifest_file))
            file_watcher_.ResetPackageBaseline(replacement->package_root);
    });
    const bool reconciled = replacement
        ? ApplyPackageChanges(catalog, {Utf8(replacement->package_root.filename())}, true)
        : ReconcileEnablement(catalog, plugin_id);
    const auto views = PluginsSummary();
    const auto found = std::find_if(views.begin(), views.end(), [&](const auto& plugin) {
        return plugin.id == plugin_id;
    });
    const bool target_quarantined = std::any_of(
        quarantined_plugins_.begin(), quarantined_plugins_.end(),
        [&](const auto& plugin) { return plugin->view.id == plugin_id; });
    const bool succeeded = !target_quarantined && found != views.end() &&
        found->enabled == enabled && (!enabled || found->state != "faulted");
    if (succeeded) {
        Log(abi::kCORE_LOG_LEVEL_V1_INFO,
            "plugin enablement applied: id=" + std::string(plugin_id) +
                " enabled=" + (enabled ? "true" : "false"));
    } else {
        std::string reason = "reconciliation=" + std::string(reconciled ? "succeeded" : "failed");
        if (target_quarantined) {
            reason += ", state=quarantined";
        } else if (found == views.end()) {
            reason += ", reason=plugin-not-present-after-reconciliation";
        } else {
            reason += ", state=" + found->state +
                " enabled=" + (found->enabled ? "true" : "false");
            if (!found->status_reason.empty()) reason += " reason=" + found->status_reason;
        }
        Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
            "plugin enablement rejected: id=" + std::string(plugin_id) +
                " enabled=" + (enabled ? "true" : "false") + " " + reason);
    }
    return succeeded;
}

namespace {
// Both a switch and a manual reload can consume a new enablement document.
// A stopped importer releases only its required providers. Unrelated pending
// edits must still wait for their own group to become ready.
std::vector<std::string> TakeReleasedUpdates(const auto& plugins,
    const abc::PluginCatalogSnapshot& disk, const auto& decisions,
    std::vector<std::string>& deferred) {
    std::vector<std::string> updates;
    if (deferred.empty()) return updates;
    std::unordered_set<std::string> released;
    for (auto i = plugins.rbegin(); i != plugins.rend(); ++i) {
        const auto& plugin = **i;
        const auto decision = decisions.find(plugin.view.id);
        if (decision == decisions.end() ||
            (decision->second.enabled && !released.contains(plugin.view.id))) continue;
        for (const auto& dep : plugin.shadow_generation.manifest.dependencies) {
            if (!dep.optional) released.insert(dep.id);
        }
        if (!decision->second.enabled || !disk.Find(plugin.view.id)) continue;
        const auto name = Utf8(plugin.view.package_directory.filename());
        if (std::erase(deferred, name)) updates.push_back(name);
    }
    return updates;
}
}  // namespace

bool PluginManager::ReconcileEnablement(
    const abc::PluginCatalogSnapshot& disk_catalog, std::string_view requested) {
    const auto running = RunningCatalog(disk_catalog);
    const auto& catalog = running ? *running : disk_catalog;
    const auto decisions = enablement_store_.Resolve(catalog);
    const auto active = [&](std::string_view id) {
        return std::any_of(plugins_.begin(), plugins_.end(), [&](const auto& plugin) {
            return plugin->view.id == id;
        });
    };
    const auto quarantined = [&](std::string_view id) {
        return std::any_of(
            quarantined_plugins_.begin(), quarantined_plugins_.end(),
            [&](const auto& plugin) { return plugin->view.id == id; });
    };

    // Requesting an already enabled plugin retries its activation and required
    // providers. Editing a different switch must leave prior faults isolated.
    std::unordered_set<std::string> retry;
    const auto request = [&](const auto& self, std::string_view id) -> void {
        const auto* entry = catalog.Find(id);
        if (!entry || !retry.emplace(id).second) return;
        for (const auto& dependency : entry->manifest->dependencies) {
            if (!dependency.optional) self(self, dependency.id);
        }
    };
    const auto target = decisions.find(requested);
    if (target != decisions.end() && target->second.enabled) request(request, requested);
    const abc::PluginDependencyPlan plan = abc::ResolvePluginDependencies(catalog);
    // A manual provider retry also recovers failed activations downstream. Walk
    // in load order so a healthy intermediate does not hide a failed consumer.
    // Never restart a live generation or a sibling sharing another provider here.
    if (!retry.empty() && std::ranges::any_of(disabled_plugins_, [](const auto& item) {
            return item.second.state == "faulted";
        })) {
        std::unordered_set<std::string> downstream{std::string(requested)};
        for (const auto& id : plan.load_order) {
            if (!decisions.at(id).enabled) continue;
            const auto& dependencies = catalog.Find(id)->manifest->dependencies;
            if (std::ranges::none_of(dependencies, [&](const auto& dep) {
                    return !dep.optional && downstream.contains(dep.id);
                })) continue;
            downstream.insert(id);
            if (disabled_plugins_.contains(id)) retry.insert(id);
        }
    }
    std::unordered_map<std::string, const abc::PluginManifest*> retained;
    for (const auto& plugin : plugins_) {
        const auto decision = decisions.find(plugin->view.id);
        const auto* node = plan.Find(plugin->view.id);
        const auto* entry = catalog.Find(plugin->view.id);
        if ((!plugin->faulted || !retry.contains(plugin->view.id)) &&
            decision != decisions.end() && decision->second.enabled &&
            node != nullptr && node->state == abc::PluginDependencyState::Ready &&
            entry != nullptr) {
            retained.emplace(plugin->view.id, &*entry->manifest);
        }
    }
    // A watcher notification may still be in flight. A running generation
    // needs its original providers until its own stop has completed.
    const auto missing_provider = [&](const abc::PluginManifest& manifest) {
        return std::any_of(manifest.dependencies.begin(), manifest.dependencies.end(),
            [&](const auto& dependency) {
                return !dependency.optional && !retained.contains(dependency.id);
            });
    };
    bool narrowed = true;
    while (narrowed) {
        narrowed = false;
        for (const auto& plugin : plugins_) {
            const auto& id = plugin->view.id;
            const auto found = retained.find(id);
            if (found == retained.end()) continue;
            if (missing_provider(plugin->shadow_generation.manifest) || missing_provider(*found->second)) {
                retained.erase(found);
                narrowed = true;
            }
        }
    }

    // A package may have changed or disappeared on disk since a failed
    // stop. Only its loaded generation describes the dependencies still in use.
    std::unordered_set<std::string> protected_dependencies;
    const auto protect_required_dependencies = [&](const auto& self, const LoadedPlugin& plugin) -> void {
        for (const auto& dependency : plugin.shadow_generation.manifest.dependencies) {
            if (dependency.optional || !protected_dependencies.insert(dependency.id).second) continue;
            const auto found = std::find_if(plugins_.begin(), plugins_.end(), [&](const auto& candidate) {
                return candidate->view.id == dependency.id;
            });
            if (found != plugins_.end()) self(self, **found);
        }
    };
    for (const auto& plugin : quarantined_plugins_) {
        protect_required_dependencies(protect_required_dependencies, *plugin);
    }

    const auto updates = TakeReleasedUpdates(plugins_, disk_catalog, decisions, deferred_package_changes_);
    bool stopped = true;
    // The new catalog describes the next load order. Only reverse activation
    // order also covers consumers removed or replaced on disk during use.
    for (std::size_t index = plugins_.size(); index > 0; --index) {
        const auto& id = plugins_[index - 1]->view.id;
        if (retained.contains(id)) continue;
        if (protected_dependencies.contains(id)) {
            stopped = false;
            continue;
        }
        if (!UnloadIndicesWithDeadline({index - 1}, true, kEnablementStopTimeout)) {
            stopped = false;
            protect_required_dependencies(protect_required_dependencies, *quarantined_plugins_.back());
        }
    }

    // A new ID can take over an inactive package before the watcher settles.
    // Only a valid replacement supersedes the prior row. Keep failed entries
    // retryable during a partial write or temporary directory move.
    std::erase_if(disabled_plugins_, [&](const auto& item) {
        return !disk_catalog.Find(item.first) && std::ranges::any_of(disk_catalog.Entries(), [&](const auto& entry) {
            return entry.LoadCandidate() && entry.package_root == item.second.package_directory;
        });
    });

    // Refresh every catalog view, including entries whose resolved boolean did
    // not change but whose explanation changed from a default to an override or
    // to a dependency-derived reason.
    for (const auto& [id, decision] : decisions) {
        const auto* entry = catalog.Find(id);
        if (entry == nullptr) continue;
        if (quarantined(id) || active(id)) {
            disabled_plugins_.erase(id);
        } else if (!decision.enabled) {
            // A removed dependent participates in the persisted switch but
            // should not reappear in the UI as an installed package.
            if (id != requested && running && std::ranges::none_of(disk_catalog.Entries(), [&](const auto& disk) {
                    return disk.package_root == entry->package_root;
                })) continue;
            PublishInactive(*entry, "disabled", decision.reason);
        } else if (const auto prior = disabled_plugins_.find(id); prior != disabled_plugins_.end() &&
                   (prior->second.state != "faulted" || retry.contains(id))) {
            disabled_plugins_.erase(prior);
        }
    }

    // Finish all requested stops and clear explicit retry faults first. Apply
    // released updates before new consumers can bind to an older generation.
    bool loaded = updates.empty() || ApplyPackageChanges(disk_catalog, updates);
    for (const std::string& id : plan.load_order) {
        const auto decision = decisions.find(id);
        if (decision == decisions.end() || !decision->second.enabled || active(id) ||
            disabled_plugins_.contains(id)) continue;
        const abc::PluginCatalogEntry* entry = disk_catalog.Find(id);
        if (entry == nullptr || !entry->manifest || quarantined(id)) {
            loaded = false;
            continue;
        }

        bool publishing{};
        RunPluginLoadStep([&] { publishing = detail::PluginPublicationBusy(entry->package_root); });
        if (publishing) {
            DeferNewPublication(deferred_package_changes_, next_periodic_maintenance_ms_,
                Utf8(entry->package_root.filename()));
            PublishInactive(*entry, "dependency-blocked", "Plugin package is still being published");
            loaded = false;
            continue;
        }
        if (!deferred_package_changes_.empty())
            std::erase(deferred_package_changes_, Utf8(entry->package_root.filename()));
        ActivationFailure failure;
        if (!LoadCatalogEntry(*entry, &failure)) {
            PublishInactive(*entry, failure.dependency_blocked ? "dependency-blocked" : "faulted",
                failure.message.empty() ? "plugin activation failed" : std::move(failure.message));
            loaded = false;
        } else {
            disabled_plugins_.erase(id);
        }
    }

    // Nodes omitted from load_order have a statically invalid dependency plan.
    // Publish a deterministic blocked view rather than silently leaving the
    // configured-enabled plugin absent from the runtime snapshot.
    for (const auto& [id, decision] : decisions) {
        if (!decision.enabled || active(id)) continue;
        if (quarantined(id)) {
            loaded = false;
            continue;
        }
        const auto* entry = catalog.Find(id);
        if (entry == nullptr) continue;
        if (!disabled_plugins_.contains(id)) {
            const auto* node = plan.Find(id);
            const std::string reason = node != nullptr && !node->diagnostics.empty()
                ? node->diagnostics.front()
                : "plugin did not publish an active generation";
            PublishInactive(*entry, "dependency-blocked", reason);
        }
        loaded = false;
    }

    return stopped && loaded;
}

void PluginManager::UnloadAll() {
    static_cast<void>(StopForRuntime());
}

bool PluginManager::StopForRuntime(std::chrono::milliseconds timeout) {
    // Quarantined generations still prevent a successful stop. Keep their original
    // failure snapshots, including callbacks that may have returned since then.
    // No pending publication may start another generation after stop. LoadAll
    // takes a fresh baseline if this manager is subsequently reused.
    RunPluginLoadStep([&] {
        file_watcher_.Stop();
        enablement_file_watcher_.Stop();
    });
    pending_enablement_reload_.store(false, std::memory_order_release);
    deferred_package_changes_.clear();
    std::vector<std::size_t> indices;
    indices.reserve(plugins_.size());
    for (std::size_t index = 0; index < plugins_.size(); ++index) indices.push_back(index);
    {
        std::scoped_lock lock(stop_diagnostics_mutex_);
        std::erase_if(stop_diagnostics_, [](const auto& entry) { return entry.reason.empty(); });
    }
    const bool stopped = UnloadIndicesWithDeadline(indices, true, timeout);
    return stopped && quarantined_plugins_.empty();
}

void PluginManager::UnloadIndices(
    const std::vector<std::size_t>& indices, const bool retire_shadow_generations) {
    static_cast<void>(UnloadIndicesWithDeadline(
        indices, retire_shadow_generations, std::chrono::milliseconds(5000)));
}

bool PluginManager::UnloadIndicesWithDeadline(
    const std::vector<std::size_t>& indices,
    const bool retire_shadow_generations,
    const std::chrono::milliseconds timeout) {
    std::vector<std::size_t> ordered = indices;
    std::sort(ordered.begin(), ordered.end(), std::greater<>());
    ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());
    const auto deadline = StopDeadlineAfter(timeout);
    bool all_stopped = true;
    std::future<void> retirement;
    for (const std::size_t index : ordered) {
        if (index >= plugins_.size()) continue;
        auto& plugin = *plugins_[index];
        const std::shared_ptr<abc::PluginScope> scope = plugin.scope;
        const std::uint64_t generation = plugin.view.generation;
        const std::size_t resources_before = scope == nullptr ? 0 : scope->Resources().size();
        bool quarantine{};
        bool timed_out{};
        bool drained = scope == nullptr;
        std::string quarantine_reason;
        // A failed consumer may still call into its required providers.
        // Unload runs in reverse activation order, so retaining each direct
        // provider also protects the rest of the chain.
        for (const auto& consumer : quarantined_plugins_) {
            const auto& required = consumer->shadow_generation.manifest.dependencies;
            if (std::any_of(required.begin(), required.end(), [&](const auto& dependency) {
                    return !dependency.optional && dependency.id == plugin.view.id;
                })) {
                quarantine = true;
                quarantine_reason = "required by quarantined plugin: " + consumer->view.id;
                break;
            }
        }

        // Freeze every generation before inspecting the remaining deadline.
        // Even a generation reached after the global deadline must have its
        // queued dispatcher work cancelled before it is quarantined.
        if (scope != nullptr) {
            scope->FreezeCallbackSources();
            if (queued_callback_canceller_) {
                RunPluginLoadStep([&] {
                    try { queued_callback_canceller_(plugin.view.id, generation); } catch (...) {}
                });
            }
        }

        if (!quarantine && scope != nullptr) {
            bool revoked{};
            RunPluginLoadStep([&] {
                const bool extension_revoked = RevokeExtensions(
                    plugin, deadline, PluginExtensionRevokePhase::PreStop);
                const bool platform_revoked = platform_services_ == nullptr || platform_services_->RevokeScope(
                        ScopedPlatformOwner(plugin.service_context), deadline,
                        abc::ScopedPlatformRevokePhase::PreStop);
                revoked = extension_revoked && platform_revoked;
            });
            if (!revoked) {
                quarantine = true;
                timed_out = StopRemaining(deadline) == std::chrono::milliseconds::zero();
                quarantine_reason = "callback source revocation failed";
            }
        }

        const auto remaining_before_stop = StopRemaining(deadline);
        if (!quarantine && remaining_before_stop == std::chrono::milliseconds::zero()) {
            quarantine = true;
            timed_out = true;
            drained = false;
            quarantine_reason = "host stop deadline exceeded";
        }

        // Freeze publication sources before cancelling queued work and draining
        // ordinary generation leases.  The optional dispatcher hook lets the
        // production composition root cancel owner/generation queues here.
        if (!quarantine && scope != nullptr) {
            RunPluginLoadStep([&] { drained = scope->BeginStop(StopRemaining(deadline)); });
            if (!drained) {
                quarantine = true;
                timed_out = true;
                quarantine_reason = "callback barrier timed out";
            }
        }

        if (!quarantine && scope != nullptr) {
            const auto cleanup = RunGameStopCleanups(plugin, deadline);
            if (cleanup.code != abi::kSTATUS_V1_OK) {
                quarantine = true;
                timed_out = cleanup.code == abi::kSTATUS_V1_TIMEOUT;
                quarantine_reason = timed_out ? "game stop cleanup timed out" : "game stop cleanup failed";
            }
        }

#if ABC_SDK_HAS_UNITY
        // Unity's lifecycle contract keeps resources through Game cleanup,
        // then retains only config schemas for the final save in on_stop.
        if (!quarantine && scope != nullptr) {
            RunPluginLoadStep([&] {
                static_cast<void>(scope->RevokeAllExcept(abc::PluginResourceKind::Config));
            });
        }
#endif

        if (!quarantine && plugin.started &&
            plugin.descriptor_v1.on_stop != nullptr) {
            auto stop_lease = scope == nullptr
                ? abc::PluginScope::CallbackLease{}
                : scope->AcquireLifecycleLease(generation);
            if (scope != nullptr && !stop_lease) {
                quarantine = true;
                quarantine_reason = "lifecycle lease unavailable";
            } else {
                auto result = std::make_shared<abi::StatusV1>(StatusV1(abi::kSTATUS_V1_FAILED));
                const auto stop = plugin.descriptor_v1.on_stop;
                void* context = plugin.plugin_context;
                const auto remaining = StopRemaining(deadline);
                const std::uint32_t stop_deadline = remaining.count() <= 0
                    ? 0u
                    : static_cast<std::uint32_t>(
                          (std::min)(remaining.count(),
                              static_cast<std::int64_t>(UINT32_MAX)));
                // Returning from on_stop does not finish thread-local cleanup.
                // Wait for the thread itself, outside the render gate, and keep
                // the same deadline and generation ownership through its exit.
                DWORD waited{};
                RunPluginLoadStep([&] {
                    std::thread stop_thread([scope, generation, stop, context, stop_deadline,
                        lease = std::move(stop_lease), result] {
                        ScopedPluginCallback callback_scope(scope, generation, true);
                        try { *result = stop(context, stop_deadline); } catch (...) {}
                    });
                    const auto budget = StopRemaining(deadline);
                    const DWORD wait_ms = budget == std::chrono::milliseconds::max() ? INFINITE :
                        static_cast<DWORD>((std::min)(budget.count(), static_cast<std::int64_t>(INFINITE - 1)));
                    waited = WaitForSingleObject(stop_thread.native_handle(), wait_ms);
                    if (waited == WAIT_OBJECT_0) stop_thread.join();
                    else stop_thread.detach();
                });
                if (waited != WAIT_OBJECT_0) {
                    quarantine = true;
                    timed_out = waited == WAIT_TIMEOUT;
                    quarantine_reason = timed_out ? "on_stop timed out" : "on_stop thread wait failed";
                } else {
                    const auto& status = *result;
                    if (status.code != abi::kSTATUS_V1_OK) {
                        quarantine = true;
                        quarantine_reason =
                            "on_stop status=" + std::to_string(status.code);
                    }
                }
            }
        }

        // Config schemas remain scoped through on_stop so plugins can use the
        // durable Config ABI for their final save. Now that on_stop has
        // finished, revoke all scoped platform resources and ledger entries in
        // a single pass before on_unload and module release.
        if (!quarantine && scope != nullptr) {
            bool platform_revoked{};
            RunPluginLoadStep([&] {
                const bool extension_revoked = RevokeExtensions(
                    plugin, deadline, PluginExtensionRevokePhase::Final);
                const bool common_revoked = platform_services_ == nullptr || platform_services_->RevokeScope(
                    ScopedPlatformOwner(plugin.service_context), deadline);
                platform_revoked = extension_revoked && common_revoked;
            });
            if (!platform_revoked) {
                quarantine = true;
                timed_out = StopRemaining(deadline) == std::chrono::milliseconds::zero();
                quarantine_reason = "platform hook revocation failed";
            } else {
                static_cast<void>(scope->RevokeAll());
            }
        }

        if (!quarantine) {
            bool quiesced{};
            RunPluginLoadStep([&] { quiesced = QuiescePluginModule(plugin.module, deadline); });
            if (!quiesced) {
                quarantine = true;
                timed_out = true;
                quarantine_reason = "plugin callback frames did not quiesce before on_unload";
            }
        }
        if (!quarantine) {
            auto unload_lease = scope == nullptr
                ? abc::PluginScope::CallbackLease{}
                : scope->AcquireLifecycleLease(generation);
            if (plugin.loaded) {
                ScopedPluginCallback callback_scope(scope, generation, true);
                if (!unload_lease && scope != nullptr) {
                    quarantine = true;
                    quarantine_reason = "lifecycle lease unavailable for on_unload";
                } else {
                    RunPluginLoadStep([&] {
                        try { plugin.descriptor_v1.on_unload(plugin.plugin_context); } catch (...) {
                            quarantine = true;
                            quarantine_reason = "on_unload raised an exception";
                        }
                    });
                }
            }
        }
        if (!quarantine) {
            plugin.loaded = false;
            plugin.started = false;
            plugin.plugin_context = nullptr;
            // Match PluginHost: the pre-callback drain protects on_unload.
            // Unload owns the final drain and retains the image on failure.
            bool module_unloaded{};
            RunPluginLoadStep([&] { module_unloaded = plugin.module == nullptr || plugin.module->Unload(deadline); });
            if (!module_unloaded) {
                quarantine = true;
                timed_out = StopRemaining(deadline) == std::chrono::milliseconds::zero();
                quarantine_reason = timed_out ? "plugin image threads did not quiesce"
                                              : "plugin module unload failed";
            }
        }

        if (quarantine) {
            all_stopped = false;
            plugin.MarkFaulted();
            plugin.view.state = "quarantined";
            plugin.view.status_reason = quarantine_reason;
            const std::size_t in_flight = scope == nullptr ? 0 : scope->InFlightCallbacks();
            {
                std::scoped_lock lock(stop_diagnostics_mutex_);
                stop_diagnostics_.push_back({
                    plugin.view.id, generation, drained, timed_out,
                    in_flight, resources_before, quarantine_reason});
            }
            Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
                "plugin quarantined after stop failure: " + plugin.view.id +
                " " + quarantine_reason);
            quarantined_plugins_.push_back(std::move(plugins_[index]));
            plugins_.erase(plugins_.begin() + static_cast<std::ptrdiff_t>(index));
            plugins_generation_.fetch_add(1, std::memory_order_release);
            continue;
        }

        {
            std::scoped_lock lock(stop_diagnostics_mutex_);
            stop_diagnostics_.push_back({
                plugin.view.id, generation, drained, false, 0, resources_before, {}});
        }
        // Removing a resource tree can take several frames. The generation
        // is frozen and unloaded, so unrelated windows can keep drawing.
        if (retire_shadow_generations) {
            RunPluginLoadStep([&] {
                // Overlap one retired package's file I/O with the next stop.
                // The worker never owns a live module or a callback scope.
                if (retirement.valid()) retirement.get();
                if (ordered.size() >= 3 && index != ordered.back()) {
                    try {
                        retirement = std::async(std::launch::async,
                            [this, old = plugin.shadow_generation] { shadow_store_->Retire(old); });
                        return;
                    } catch (...) {
                        // A worker allocation failure must not interrupt shutdown.
                    }
                }
                shadow_store_->Retire(plugin.shadow_generation);
            });
        }
        plugins_.erase(plugins_.begin() + static_cast<std::ptrdiff_t>(index));
        plugins_generation_.fetch_add(1, std::memory_order_release);
    }
    // The last provider may have been quarantined instead of retired.
    if (retirement.valid()) RunPluginLoadStep([&] { retirement.get(); });
    return all_stopped;
}

void PluginManager::LoadPersistentUiWindowState() {
    try {
        std::error_code error;
        if (!std::filesystem::exists(ui_window_state_file_, error)) {
            if (error) throw std::filesystem::filesystem_error(
                "UI window state existence check failed", ui_window_state_file_, error);
            return;
        }
        // A failed import leaves an empty model. Do not overwrite the original
        // (possibly newer) document on the next idle save or shutdown.
        ui_window_state_last_document_ = SerializeUiWindowState({}, {}, {});
        const std::uintmax_t byte_count = std::filesystem::file_size(ui_window_state_file_, error);
        if (error || byte_count > kMaximumUiWindowStateFileBytes) {
            throw std::runtime_error("UI window state file is unavailable or too large");
        }

        std::ifstream input(ui_window_state_file_, std::ios::binary);
        if (!input) throw std::runtime_error("UI window state file cannot be opened");
        const nlohmann::json document = nlohmann::json::parse(input);
        PersistentUiState state = ParseUiWindowState(document);
        if (!ui_resources_->ImportPersistentWindowState(state.windows)) {
            throw std::runtime_error("UI window state values are invalid");
        }
        ui_window_state_last_document_ = SerializeUiWindowState(
            state.windows, state.plugin_windows, state.favorites);
        {
            std::scoped_lock lock(plugin_window_visibility_mutex_);
            plugin_window_visibility_ = std::move(state.plugin_windows);
            plugin_window_visibility_epoch_.fetch_add(1, std::memory_order_release);
        }
        {
            std::scoped_lock lock(favorite_plugins_mutex_);
            favorite_plugins_ = std::move(state.favorites);
        }
    } catch (const std::exception& exception) {
        Log(abi::kCORE_LOG_LEVEL_V1_WARNING, "UI window state load failed: " + std::string(exception.what()));
    } catch (...) {
        Log(abi::kCORE_LOG_LEVEL_V1_WARNING, "UI window state load failed");
    }
}

void PluginManager::SavePersistentUiWindowState(const bool force) noexcept {
    try {
        std::scoped_lock lock(ui_window_state_mutex_);
        const auto now = std::chrono::steady_clock::now();
        if (!force && ui_window_state_last_save_ != std::chrono::steady_clock::time_point{} &&
            now - ui_window_state_last_save_ < kUiWindowStateSaveInterval) {
            return;
        }
        std::unordered_map<std::string, bool> plugin_windows;
        {
            std::scoped_lock visibility_lock(plugin_window_visibility_mutex_);
            plugin_windows = plugin_window_visibility_;
        }
        std::unordered_set<std::string> favorites;
        {
            std::scoped_lock favorites_lock(favorite_plugins_mutex_);
            favorites = favorite_plugins_;
        }
        const auto windows = ui_resources_->ExportPersistentWindowState();
        if (windows.size() > kMaximumUiPersistentWindows ||
            plugin_windows.size() > kMaximumPersistentPluginWindows ||
            favorites.size() > kMaximumPersistentPluginFavorites) {
            ui_window_state_last_save_ = now;
            throw std::runtime_error("UI window state exceeds the record limit");
        }
        const std::string document = SerializeUiWindowState(windows, plugin_windows, favorites);
        if (document == ui_window_state_last_document_) {
            ui_window_state_last_save_ = now;
            return;
        }

        std::error_code error;
        if (document.size() > kMaximumUiWindowStateFileBytes) {
            ui_window_state_last_save_ = now;
            throw std::runtime_error("UI window state exceeds the file size limit");
        }
        std::filesystem::create_directories(ui_window_state_file_.parent_path(), error);
        if (error) throw std::filesystem::filesystem_error(
            "UI window state directory create failed", ui_window_state_file_.parent_path(), error);
        const std::filesystem::path temporary = ui_window_state_file_.wstring() +
            L".tmp-" + std::to_wstring(GetCurrentProcessId());
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) throw std::runtime_error("UI window state temporary file cannot be opened");
        output << document;
        output.flush();
        output.close();
        if (!output) throw std::runtime_error("UI window state write failed");
        MoveFileWithSharingRetry(temporary, ui_window_state_file_, error,
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (error) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            throw std::system_error(error, "UI window state publish failed");
        }
        ui_window_state_last_document_ = document;
        ui_window_state_last_save_ = now;
    } catch (const std::exception& exception) {
        try {
            Log(abi::kCORE_LOG_LEVEL_V1_WARNING, "UI window state save failed: " + std::string(exception.what()));
        } catch (...) {
        }
    } catch (...) {
        try {
            Log(abi::kCORE_LOG_LEVEL_V1_WARNING, "UI window state save failed");
        } catch (...) {
        }
    }
}

void PluginManager::Maintenance() {
    static_cast<void>(MaintenancePluginState());
    PersistUiWindowState();
}

void PluginManager::SetPerformanceDiagnosticsEnabled(const bool enabled) noexcept {
    performance_diagnostics_enabled_.store(enabled, std::memory_order_relaxed);
    file_watcher_.SetDiagnosticsEnabled(enabled);
}

bool PluginManager::PerformanceDiagnosticsEnabled() const noexcept {
    return performance_diagnostics_enabled_.load(std::memory_order_relaxed);
}

bool PluginManager::HasPendingMaintenance() const noexcept {
    if (pending_ui_service_.load(std::memory_order_acquire) ||
        file_watcher_.HasChanges()) {
        return true;
    }
    if (ExtensionsRevision() !=
        observed_adapter_service_revision_.load(std::memory_order_acquire)) {
        return true;
    }
    return static_cast<std::uint64_t>(GetTickCount64()) >=
        next_periodic_maintenance_ms_.load(std::memory_order_acquire);
}

PluginMaintenanceTiming PluginManager::MaintenancePluginState() {
    const ScopedLogThreadDomain log_domain(abc::LogThreadDomain::Worker);
    // Publish copies from the existing serialized maintenance domain. Telemetry
    // never reads PluginManager from a network thread or observes render callbacks.
    const auto usage_now = std::chrono::steady_clock::now();
    if (usage_observer_ && usage_now - last_usage_observation_ >= std::chrono::minutes(1)) {
        last_usage_observation_ = usage_now;
        try {
            const auto observed_at = std::chrono::system_clock::now();
            for (const auto& plugin : plugins_) {
                if (plugin->started && !plugin->faulted && !plugin->Waiting() &&
                    (pending_usage_.size() < 256 || pending_usage_.contains(plugin->view.id)))
                    pending_usage_.insert_or_assign(plugin->view.id, observed_at);
            }
            std::vector<PluginUsageObservation> observations;
            observations.reserve(pending_usage_.size());
            for (const auto& [id, time] : pending_usage_) observations.push_back({id, time});
            if (!observations.empty()) usage_observer_(std::move(observations));
            pending_usage_.clear();
        } catch (...) {}
    }
    // Poll before retrying so a queued disable wins. A service published inside
    // PollForChanges must remain pending for a generation created by that poll.
    const auto revision = ExtensionsRevision();
    const bool adapters_changed = revision != observed_adapter_service_revision_.load(std::memory_order_relaxed);
    auto first_new_generation = next_plugin_generation_;
    const auto* service = pending_ui_service_.exchange(nullptr, std::memory_order_acq_rel);
    if (service && service != ui_service_) BindUiService(service);
    if (adapters_changed) {
        observed_adapter_service_revision_.store(revision, std::memory_order_release);
    } else if (service) {
        // Only the UI notification predates replacements that already used it.
        first_new_generation = first_generation_with_ui_;
    }
    if (service || adapters_changed) last_waiting_service_retry_ = {};
    PluginMaintenanceTiming timing{};
    if (!PerformanceDiagnosticsEnabled()) {
        PollForChanges();
        RetryWaitingForAdapterServices(first_new_generation);
    } else {
        const auto poll_started = std::chrono::steady_clock::now();
        PollForChanges();
        const auto retry_started = std::chrono::steady_clock::now();
        RetryWaitingForAdapterServices(first_new_generation);
        const auto completed = std::chrono::steady_clock::now();
        timing = {completed - retry_started, retry_started - poll_started};
    }
    // Periodic waiting-service retry is every 5s and usage telemetry every 60s.
    // A new notification may have arrived during a lifecycle callback.
    auto due = next_periodic_maintenance_ms_.load(std::memory_order_acquire);
    auto next = MaintenanceDeadline(plugins_, deferred_package_changes_, due);
    if (pending_enablement_reload_.load(std::memory_order_acquire)) next = (std::min)(next, due);
    next_periodic_maintenance_ms_.compare_exchange_strong(due, next, std::memory_order_release);
    return timing;
}

void PluginManager::RetryWaitingForAdapterServices(const std::uint64_t first_new_generation) {
    if (ui_service_ == nullptr) return;

    // The caller drives this from a 10 ms maintenance loop, so the common case has to stay
    // cheap: one atomic read plus one clock read. Built-in service readiness (UI,
    // plugin-provided services) never changes the adapter revision, which is why this timer
    // exists at all; the plugin scan only runs when the slow period is actually due.
    const auto now = std::chrono::steady_clock::now();
    constexpr std::chrono::seconds kWaitingRetryPeriod{5};
    if (last_waiting_service_retry_ != std::chrono::steady_clock::time_point{} &&
        now - last_waiting_service_retry_ < kWaitingRetryPeriod) {
        return;
    }
    last_waiting_service_retry_ = now;

    const bool waiting = std::ranges::any_of(
        plugins_, [](const auto& plugin) { return plugin->Waiting(); });
    if (!waiting) return;
    RetryWaitingPlugins(first_new_generation);
}

void PluginManager::RetryWaitingPlugins(const std::uint64_t first_new_generation) {
    for (std::size_t index = 0; index < plugins_.size();) {
        auto& plugin = plugins_[index];
        // A new generation that already tried Load/Start saw the current
        // service. A dependent parked before Load still needs its first
        // attempt when a provider starts earlier in this same pass.
        if (!plugin->Waiting() || (plugin->activation_wait == ActivationWait::Service &&
                plugin->view.generation >= first_new_generation)) {
            ++index;
            continue;
        }
        // Providers precede their consumers in activation order. A provider
        // may still be waiting, or may have failed earlier in this retry.
        if (CheckProviders(plugin->shadow_generation.manifest, plugin->view.status_reason) &&
            (!plugin->view.status_reason.empty() || Activate(*plugin))) {
            ++index;
            continue;
        }
        plugin->activation_wait = ActivationWait::None;
        Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
            "ABI v1 deferred activation failed: " + plugin->view.id);
        if (plugin->activation_rollback_failed) {
            const std::string reason = plugin->view.status_reason;
            auto rejected = std::move(plugin);
            plugins_.erase(plugins_.begin() + static_cast<std::ptrdiff_t>(index));
            QuarantineActivation(std::move(rejected), reason);
            continue;
        }
        plugin->faulted = true;
        ++index;
    }
}

void PluginManager::PersistUiWindowState() {
    const ScopedLogThreadDomain log_domain(abc::LogThreadDomain::Worker);
    SavePersistentUiWindowState();
}

void PluginManager::ReconcileWindowVisibility(LoadedPlugin& plugin) noexcept {
    if (plugin.scope == nullptr || ui_resources_ == nullptr) return;
    const std::uint64_t ui_gen = ui_resources_->WindowVisibilityGeneration();
    const std::uint64_t persist_epoch =
        plugin_window_visibility_epoch_.load(std::memory_order_acquire);
    if (ui_gen != 0 && plugin.reconciled_window_generation.load(std::memory_order_acquire) == ui_gen &&
        plugin.reconciled_persistence_epoch.load(std::memory_order_acquire) == persist_epoch) {
        return;
    }
    const abc::UiWindowGroupState windows =
        ui_resources_->WindowGroupState(plugin.scope);
    if (windows.window_count != 0) {
        plugin.view.visible = windows.open_window_count != 0;
        std::scoped_lock lock(plugin_window_visibility_mutex_);
        plugin_window_visibility_.erase(plugin.view.id);
    } else {
        std::scoped_lock lock(plugin_window_visibility_mutex_);
        const auto persisted = plugin_window_visibility_.find(plugin.view.id);
        if (persisted != plugin_window_visibility_.end()) {
            plugin.view.visible = persisted->second;
        }
    }
    if (ui_resources_->WindowVisibilityGeneration() == ui_gen &&
        plugin_window_visibility_epoch_.load(std::memory_order_acquire) == persist_epoch) {
        plugin.reconciled_window_generation.store(ui_gen, std::memory_order_release);
        plugin.reconciled_persistence_epoch.store(persist_epoch, std::memory_order_release);
    }
}

void PluginManager::SetPersistentPluginWindowVisibility(
    const std::string_view plugin_id, const bool visible) noexcept {
    try {
        std::scoped_lock lock(plugin_window_visibility_mutex_);
        plugin_window_visibility_.insert_or_assign(std::string(plugin_id), visible);
        plugin_window_visibility_epoch_.fetch_add(1, std::memory_order_release);
    } catch (...) {
    }
}

void PluginManager::SetPluginFavorite(
    const std::string_view plugin_id, const bool favorite) noexcept {
    try {
        if (plugin_id.empty() || plugin_id.size() > kMaximumPluginIdBytes) return;
        std::scoped_lock lock(favorite_plugins_mutex_);
        if (favorite) {
            favorite_plugins_.insert(std::string(plugin_id));
        } else {
            favorite_plugins_.erase(std::string(plugin_id));
        }
    } catch (...) {
    }
}

std::unordered_set<std::string> PluginManager::FavoritePlugins() const {
    std::scoped_lock lock(favorite_plugins_mutex_);
    return favorite_plugins_;
}

void PluginManager::GameUpdate(double delta_seconds) {
    g_game_update_calls.fetch_add(1, std::memory_order_relaxed);
    if (delta_seconds > 0.0) g_game_update_ticks.fetch_add(1, std::memory_order_relaxed);
    if (PluginLoadStepInProgress()) return;
    const ScopedLogThreadDomain log_domain(abc::LogThreadDomain::Game);
    for (const auto& plugin : plugins_) {
        if (plugin->faulted) continue;
        if (!plugin->started || plugin->descriptor_v1.on_update == nullptr) {
            ReconcileWindowVisibility(*plugin);
            continue;
        }
        ScopedPluginCallback callback_scope(
            plugin->scope, plugin->view.generation, false);
        if (!callback_scope.EnterFrame()) continue;
        const auto started = std::chrono::steady_clock::now();
        bool fault{};
        try { plugin->descriptor_v1.on_update(plugin->plugin_context, delta_seconds); } catch (...) {
            fault = true;
            plugin->MarkFaulted();
            plugin->view.status_reason = "Update callback raised an exception";
            Log(abi::kCORE_LOG_LEVEL_V1_ERROR, "exception in ABI v1 update: " + plugin->view.id);
        }
        const auto end = MonitorClock::now();
        const double elapsed = std::chrono::duration<double, std::milli>(end - started).count();
        plugin->update_metrics.Record(
            elapsed, fault, callback_budgets_.update_slow_milliseconds, end);
        if (callback_evidence_observer_) {
            try {
                callback_evidence_observer_({
                    PluginCallbackEvidenceKind::Update,
                    plugin->view.id,
                    plugin->view.generation,
                    GetCurrentThreadId(),
                    elapsed * 1000.0,
                    fault});
            } catch (...) {
            }
        }
        ReconcileWindowVisibility(*plugin);
    }
}

bool PluginManager::ReloadPackages(const std::vector<std::string>& package_names) {
    // Consume only the notification already queued before the read. A newer
    // document can also be visible before its own watcher has signalled.
    ConsumeEnablementWake(pending_enablement_reload_, next_periodic_maintenance_ms_,
        plugins_, deferred_package_changes_);
    abc::PluginCatalogSnapshot catalog;
    bool changed{};
    RunPluginLoadStep([&] {
        catalog = catalog_reader_.Read(plugin_directory_, host_options_.load_policy);
        if (auto incoming = ReadEnablementChange()) {
            enablement_store_ = std::move(*incoming);
            changed = true;
        }
    });
    const bool applied = ApplyPackageChanges(catalog, package_names, changed);
    if (changed) {
        Log(applied ? abi::kCORE_LOG_LEVEL_V1_INFO : abi::kCORE_LOG_LEVEL_V1_WARNING,
            std::string("plugin enablement config applied: reconciliation=") + (applied ? "succeeded" : "failed"));
    }
    return applied;
}

bool PluginManager::ApplyPackageChanges(const abc::PluginCatalogSnapshot& catalog,
    const std::vector<std::string>& requested_packages, const bool apply_enablement) {
    std::vector<std::string> combined;
    if (apply_enablement && !deferred_package_changes_.empty()) {
        const auto running = RunningCatalog(catalog);
        const auto decisions = enablement_store_.Resolve(running ? *running : catalog);
        combined = TakeReleasedUpdates(plugins_, catalog, decisions, deferred_package_changes_);
        if (!combined.empty()) combined.insert(combined.end(), requested_packages.begin(), requested_packages.end());
    }
    const auto& package_names = combined.empty() ? requested_packages : combined;
    std::string summary;
    for (const std::string& package_name : package_names) {
        if (!summary.empty()) summary += ',';
        summary += package_name;
    }
    std::unordered_set<std::string> changed(package_names.begin(), package_names.end());
    // Reload All replaces the watcher baseline. An already queued update can
    // also be locked between notification and consumption. In either case a
    // closing handle is not a new publication. Keep the live generation and
    // use the existing maintenance deadline to revisit just that package.
    std::unordered_set<std::string> busy;
    const auto now_ms = GetTickCount64();
    // If an upgrade switches providers, the current manifest does not yet
    // link the consumer to a notification for the new provider.
    std::unordered_set<std::string> active_ids;
    for (const auto& plugin : plugins_) {
        active_ids.insert(plugin->view.id);
        if (!plugin->pending_provider.empty() && changed.contains(Utf8(plugin->pending_provider.filename())))
            changed.insert(Utf8(plugin->view.package_directory.filename()));
    }
    // A replacement can bring in previously inactive providers. Check the
    // mandatory chain before resolving enablement or stopping the old graph.
    // Keep the retry on the live consumer so unrelated switches cannot lose it.
    // A locked writer can close silently. An empty file needs a subsequent
    // publication, so wait for that change instead of repeatedly rescanning it.
    std::unordered_map<std::string, bool> provider_locked;
    const auto empty_image = [](const abc::PluginCatalogEntry& entry) {
        std::error_code error;
        return std::filesystem::file_size(entry.entry_file, error) == 0;
    };
    const auto incoming_entry = [&](const PluginView& live) {
        const auto* entry = catalog.Find(live.id);
        // A replacement can change its ID in place. Check the incoming
        // manifest before retiring the generation that still owns the path.
        if (!entry || entry->package_root != live.package_directory) {
            const auto& entries = catalog.Entries();
            const auto incoming = std::ranges::find_if(entries, [&](const auto& candidate) {
                return candidate.LoadCandidate() && candidate.package_root == live.package_directory;
            });
            if (incoming != entries.end()) entry = &*incoming;
        }
        return entry;
    };
    std::optional<decltype(enablement_store_.Resolve(catalog))> incoming_decisions;
    const auto pending_provider = [&](const abc::PluginCatalogEntry* entry, bool& locked) -> std::filesystem::path {
        if (!entry || entry->manifest->dependencies.empty()) return {};
        // A disabled replacement needs no provider files. Resolve the complete
        // incoming graph so defaults, dependency vetoes and implicit enables
        // agree with the load plan even while a provider is being written.
        if (!incoming_decisions) incoming_decisions = enablement_store_.Resolve(catalog);
        if (!incoming_decisions->at(entry->manifest->id).enabled) return {};
        std::vector<const abc::PluginCatalogEntry*> pending{entry};
        std::unordered_set<std::string> visited;
        while (!pending.empty()) {
            const auto* current = pending.back();
            pending.pop_back();
            for (const auto& dep : current->manifest->dependencies) {
                if (dep.optional || active_ids.contains(dep.id) || !visited.insert(dep.id).second) continue;
                const auto* provider = catalog.Find(dep.id);
                if (!provider) {
                    // Find only indexes loadable packages. A new provider can
                    // publish its manifest before copying its entry file.
                    for (const auto& candidate : catalog.Entries()) {
                        if (candidate.status == abc::PluginCatalogStatus::InvalidPackage &&
                            candidate.Id() == dep.id) return candidate.package_root;
                    }
                    continue;
                }
                const auto name = Utf8(provider->package_root.filename());
                auto [observed, first] = provider_locked.try_emplace(name, false);
                if (first) {
                    observed->second = detail::PluginPublicationBusy(provider->package_root);
                    if (observed->second || empty_image(*provider)) busy.insert(name);
                }
                if (busy.contains(name)) {
                    locked = observed->second;
                    return provider->package_root;
                }
                pending.push_back(provider);
            }
        }
        return {};
    };
    const auto moved_entry = [&](const PluginView& view) -> const abc::PluginCatalogEntry* {
        const auto* next = catalog.Find(view.id);
        if (!next || next->package_root == view.package_directory) return nullptr;
        for (const auto& entry : catalog.Entries()) {
            if (entry.package_root == view.package_directory) return nullptr;
        }
        return next;
    };
    // Optional imports do not constrain activation order. Find all running
    // consumers before checking writers, including earlier entries and cycles.
    std::unordered_set<std::string> replacing;
    for (const auto& plugin : plugins_) {
        if (changed.contains(Utf8(plugin->view.package_directory.filename())))
            replacing.insert(plugin->view.id);
    }
    for (const auto& entry : catalog.Entries()) {
        if (entry.LoadCandidate() && changed.contains(Utf8(entry.package_root.filename())))
            replacing.insert(entry.manifest->id);
    }
    std::size_t previous_size{};
    while (previous_size != replacing.size()) {
        previous_size = replacing.size();
        for (const auto& plugin : plugins_) {
            if (replacing.contains(plugin->view.id)) continue;
            const auto imports_replacement = [&](const auto& dep) { return replacing.contains(dep.id); };
            const auto* next = catalog.Find(plugin->view.id);
            if (std::ranges::any_of(plugin->shadow_generation.manifest.dependencies, imports_replacement) ||
                (next && std::ranges::any_of(next->manifest->dependencies, imports_replacement)))
                replacing.insert(plugin->view.id);
        }
    }
    auto unowned = changed;
    for (const auto& plugin : plugins_) {
        const auto& path = plugin->view.package_directory;
        auto package = Utf8(path.filename());
        // A directory move publishes the same ID under a new name. Validate
        // that source before draining the old generation and its consumers.
        const auto* moved = moved_entry(plugin->view);
        if (moved) {
            const bool requested = changed.erase(package) != 0;
            unowned.erase(package);
            package = Utf8(moved->package_root.filename());
            if (requested) {
                changed.insert(package);
                unowned.insert(package);
            }
        }
        if (!unowned.erase(package) && !replacing.contains(plugin->view.id)) continue;
        bool locked{};
        RunPluginLoadStep([&] {
            const auto& source = moved ? moved->package_root : path;
            locked = detail::PluginPublicationBusy(source);
            // A closed but truncated image is still an incomplete publication.
            // Only check packages being replaced. A live provider can continue
            // serving an independently reloaded consumer until its own update.
            if (!locked) {
                const auto* incoming = moved ? moved : incoming_entry(plugin->view);
                if (moved && moved->MatchesManifestFile(moved->manifest_file))
                    file_watcher_.ResetPackageBaseline(source);
                plugin->pending_provider = incoming && empty_image(*incoming)
                    ? source : pending_provider(incoming, locked);
            } else if (moved) plugin->pending_provider = source;
            else plugin->pending_provider.clear();
        });
        if (locked || !plugin->pending_provider.empty()) busy.insert(package);
        if (locked) {
            plugin->publication_retry_ms = now_ms + kPublicationRetryMs;
            next_periodic_maintenance_ms_.store((std::min)(plugin->publication_retry_ms,
                next_periodic_maintenance_ms_.load(std::memory_order_relaxed)), std::memory_order_release);
        } else {
            plugin->publication_retry_ms = 0;
        }
    }
    for (const auto& entry : catalog.Entries()) {
        if (unowned.empty()) break;
        const auto name = Utf8(entry.package_root.filename());
        if (!unowned.erase(name) || provider_locked.contains(name)) continue;
        bool locked{};
        RunPluginLoadStep([&] { locked = detail::PluginPublicationBusy(entry.package_root); });
        if (locked) {
            busy.insert(name);
            DeferNewPublication(deferred_package_changes_, next_periodic_maintenance_ms_, name);
        }
    }
    // Reject partial writes before draining callbacks. A removed directory has
    // no catalog entry and still follows the normal unload path.
    bool rejected = false;
    std::unordered_set<std::string> incomplete;
    std::unordered_set<std::string> rejected_providers;
    std::vector<const abc::PluginCatalogEntry*> arrivals;
    for (const auto& entry : catalog.Entries()) {
        const auto package = Utf8(entry.package_root.filename());
        if (entry.LoadCandidate() && !busy.contains(package)) continue;
        const bool requested = changed.erase(package) != 0;
        bool owned = false;
        for (const auto& plugin : plugins_) {
            if (plugin->view.package_directory != entry.package_root &&
                moved_entry(plugin->view) != &entry) continue;
            owned = true;
            incomplete.insert(plugin->view.id);
            if (requested) rejected_providers.insert(plugin->view.id);
        }
        // New packages can be discovered by a watcher or a consumer upgrade.
        // Keep either addressable while the writer finishes, without exposing
        // a pending rename or replacing an existing generation's status.
        if (!owned && entry.LoadCandidate() && !active_ids.contains(entry.manifest->id)) {
            const auto prior = disabled_plugins_.find(entry.manifest->id);
            if (prior == disabled_plugins_.end()) {
                if (std::ranges::none_of(disabled_plugins_, [&](const auto& item) {
                        return item.second.package_directory == entry.package_root;
                    })) arrivals.push_back(&entry);
            } else if (prior->second.state == "disabled" && prior->second.package_directory == entry.package_root) {
                // A known disabled package has no generation to retry either.
                // Recheck its choice below in case a new consumer now needs it.
                arrivals.push_back(&entry);
            }
        }
        if (requested) {
            rejected = true;
            Log(abi::kCORE_LOG_LEVEL_V1_WARNING, "plugin package reload rejected: " + package +
                (busy.contains(package) ? " package is still being published" :
                    entry.issues.empty() ? std::string{} : " " + entry.issues.front().message));
        }
    }
    // Resolve against the live manifest during partial writes. Keep the disk
    // catalog as the only source of new binaries. Stop disabled generations in
    // the same transaction so unrelated failures can still use their shadows.
    const auto running = RunningCatalog(catalog, &changed);
    const auto& effective = running ? *running : catalog;
    const auto decisions = incoming_decisions && !running
        ? std::move(*incoming_decisions) : enablement_store_.Resolve(effective);
    for (const auto* entry : arrivals) {
        const auto& decision = decisions.at(entry->manifest->id);
        if (decision.enabled) PublishInactive(*entry, "dependency-blocked", "Plugin package is still being published");
        else PublishInactive(*entry, "disabled", decision.reason);
    }
    std::unordered_set<std::string> affected;
    for (const auto& plugin : plugins_) {
        const auto& id = plugin->view.id;
        const auto decision = decisions.find(id);
        if (decision != decisions.end() && !decision->second.enabled) {
            affected.insert(id);
            incomplete.erase(id);
        }
    }
    if (apply_enablement) {
        // An enablement notification may also concern a package whose files
        // did not change. Attempt each requested activation at most once.
        for (const auto& entry : effective.Entries()) {
            if (!entry.LoadCandidate() || busy.contains(Utf8(entry.package_root.filename()))) continue;
            const auto& id = entry.manifest->id;
            const auto prior = disabled_plugins_.find(id);
            if (prior != disabled_plugins_.end() && prior->second.state == "faulted" && decisions.at(id).enabled)
                continue;
            if (std::none_of(plugins_.begin(), plugins_.end(), [&](const auto& plugin) {
                    return plugin->view.id == id;
                })) affected.insert(id);
        }
    }
    // A consumer update can arrive before the watcher reports a provider
    // directory being moved. Do not stop a working generation just to load
    // its shadow again. Explicit provider removal still drains its consumers.
    for (const auto& plugin : plugins_) {
        const auto* next = catalog.Find(plugin->view.id);
        if (!next || affected.contains(plugin->view.id)) continue;
        for (const auto& dep : next->manifest->dependencies) {
            if (dep.optional || effective.Find(dep.id)) continue;
            const auto live = std::ranges::find_if(plugins_, [&](const auto& p) { return p->view.id == dep.id; });
            if (live != plugins_.end() && !changed.contains(Utf8((*live)->view.package_directory.filename()))) {
                incomplete.insert(plugin->view.id);
                break;
            }
        }
    }
    if (!incomplete.empty()) {
        // Running generations are in activation order. A consumer cannot be
        // restarted without its providers, nor a provider without its consumers.
        std::vector<std::filesystem::path> waiting;
        for (const auto& plugin : plugins_) {
            const auto& manifest = plugin->shadow_generation.manifest;
            for (const auto& dep : manifest.dependencies) {
                if (dep.optional || !incomplete.contains(dep.id)) continue;
                incomplete.insert(manifest.id);
                // The next provider publication will retry every mandatory
                // importer. Park settled edits until that group can restart.
                if (rejected_providers.contains(dep.id) && rejected_providers.insert(manifest.id).second &&
                    !plugin->view.restored_after_failed_reload && catalog.Find(manifest.id)) {
                    waiting.push_back(plugin->view.package_directory);
                }
            }
        }
        if (!waiting.empty()) RunPluginLoadStep([&] {
            for (const auto& path : waiting) file_watcher_.ResetPackageBaseline(path);
        });
        for (auto i = plugins_.rbegin(); i != plugins_.rend(); ++i) {
            const auto& plugin = **i;
            if (!incomplete.contains(plugin.view.id)) continue;
            for (const auto& dep : plugin.shadow_generation.manifest.dependencies) {
                if (!dep.optional) incomplete.insert(dep.id);
            }
            const auto package = Utf8(plugin.view.package_directory.filename());
            // The batch uses the published name after a move. Keep the live
            // name in the retry queue so Reload() can find the whole group.
            const auto* moved = moved_entry(plugin.view);
            if (catalog.Find(plugin.view.id) &&
                changed.erase(moved ? Utf8(moved->package_root.filename()) : package)) {
                if (std::ranges::find(deferred_package_changes_, package) == deferred_package_changes_.end())
                    deferred_package_changes_.push_back(package);
                rejected = true;
                Log(abi::kCORE_LOG_LEVEL_V1_WARNING, "plugin dependency update deferred: " + package);
            }
        }
    }
    if (changed.empty() && affected.empty()) return false;
    // A config-only stop must not restart optional importers. Track actual
    // package replacements separately, even in a mixed watcher batch.
    std::unordered_set<std::string> reloading;
    for (const auto& plugin : plugins_) {
        if (changed.contains(Utf8(plugin->view.package_directory.filename()))) {
            reloading.insert(plugin->view.id);
        }
    }
    for (const auto& [id, plugin] : disabled_plugins_) {
        if (changed.contains(Utf8(plugin.package_directory.filename()))) reloading.insert(id);
    }
    for (const auto& entry : catalog.Entries()) {
        if (entry.LoadCandidate() && changed.contains(Utf8(entry.package_root.filename()))) {
            reloading.insert(entry.manifest->id);
        }
    }
    affected.insert(reloading.begin(), reloading.end());
    bool expanded = true;
    while (expanded) {
        expanded = false;
        const auto include_consumer = [&](const abc::PluginManifest& manifest) {
            if (reloading.contains(manifest.id)) return;
            if (!busy.empty()) {
                const auto* entry = catalog.Find(manifest.id);
                if (entry && busy.contains(Utf8(entry->package_root.filename()))) return;
            }
            for (const auto& dep : manifest.dependencies) {
                if (reloading.contains(dep.id) && (!dep.optional ||
                    (!incomplete.contains(manifest.id) && catalog.Find(manifest.id)))) {
                    reloading.insert(manifest.id);
                    affected.insert(manifest.id);
                    expanded = true;
                    return;
                }
                if (!dep.optional && affected.contains(dep.id) && affected.insert(manifest.id).second)
                    expanded = true;
            }
        };
        for (const auto& entry : effective.Entries()) {
            // A partial replacement may already declare a different ID or
            // dependency. Only its running generation can hold providers.
            if (!entry.LoadCandidate()) continue;
            include_consumer(*entry.manifest);
            // A replacement can introduce an installed provider that was
            // previously disabled by default. Start just the missing ones.
            if (!affected.contains(entry.manifest->id) || !decisions.at(entry.manifest->id).enabled) continue;
            for (const auto& dependency : entry.manifest->dependencies) {
                if (dependency.optional || affected.contains(dependency.id)) continue;
                const auto provider = decisions.find(dependency.id);
                if (provider == decisions.end() || !provider->second.enabled) continue;
                if (std::none_of(plugins_.begin(), plugins_.end(), [&](const auto& plugin) {
                        return plugin->view.id == dependency.id;
                    })) {
                    affected.insert(dependency.id);
                    expanded = true;
                }
            }
        }
        for (const auto& plugin : plugins_) include_consumer(plugin->shadow_generation.manifest);
        for (const auto& plugin : quarantined_plugins_) include_consumer(plugin->shadow_generation.manifest);
    }

    // A generation that refused to stop still owns its shadow and may use
    // its original providers. Keep these out of the reload, even on retry.
    const auto exclude_quarantined = [&] {
        const auto exclude = [&](const auto& self, const LoadedPlugin& plugin) -> void {
            if (!affected.erase(plugin.view.id)) return;
            rejected = true;
            Log(abi::kCORE_LOG_LEVEL_V1_ERROR,
                "plugin package reload stopped by quarantined generation: " + plugin.view.id);
            for (const auto& dep : plugin.shadow_generation.manifest.dependencies) {
                if (dep.optional || !affected.contains(dep.id)) continue;
                const auto provider = std::find_if(plugins_.begin(), plugins_.end(),
                    [&](const auto& loaded) { return loaded->view.id == dep.id; });
                if (provider != plugins_.end()) self(self, **provider);
            }
        };
        for (const auto& plugin : quarantined_plugins_) exclude(exclude, *plugin);
    };
    exclude_quarantined();
    if (affected.empty() && rejected) return false;
    struct RollbackCandidate {
        std::string id;
        std::filesystem::path source;
        std::filesystem::path package_directory;
        abc::PluginShadowGeneration shadow_generation;
    };
    std::vector<RollbackCandidate> rollback_candidates;
    std::unordered_map<std::string, std::filesystem::path> restored_sources;
    std::vector<std::size_t> unload_indices;
    std::vector<const abc::PluginCatalogEntry*> included_packages;
    for (std::size_t index = 0; index < plugins_.size(); ++index) {
        if (!affected.contains(plugins_[index]->view.id)) continue;
        const auto& plugin = *plugins_[index];
        // A rejected DLL can still roll back after a move. The module comes
        // from the retained shadow, but its next retry belongs to the new path.
        const auto* moved = moved_entry(plugin.view);
        const auto& directory = moved ? moved->package_root : plugin.view.package_directory;
        const auto package = Utf8(directory.filename());
        if (!changed.contains(package)) {
            if (running && plugin.view.restored_after_failed_reload) {
                const auto* entry = running->Find(plugin.view.id);
                if (entry && entry->package_root == plugin.view.package_directory)
                    restored_sources.emplace(plugin.view.id, plugin.shadow_generation.package_root);
            } else if (reloading.contains(plugin.view.id)) {
                if (const auto* entry = catalog.Find(plugin.view.id)) {
                    included_packages.push_back(entry);
                    std::erase(deferred_package_changes_, package);
                }
            }
        }
        rollback_candidates.push_back({
            plugin.view.id, moved ? moved->entry_file : plugin.view.source,
            directory, plugin.shadow_generation});
        unload_indices.push_back(index);
    }
    // Dependency expansion can activate a newly published consumer or provider
    // before its own watcher notification settles. Consume that revision before
    // stop or load callbacks can publish a different one.
    for (const auto& id : affected) {
        if (active_ids.contains(id)) continue;
        const auto* entry = catalog.Find(id);
        if (!entry || !decisions.at(id).enabled) continue;
        const auto package = Utf8(entry->package_root.filename());
        if (changed.contains(package) || busy.contains(package)) continue;
        included_packages.push_back(entry);
        std::erase(deferred_package_changes_, package);
    }
    if (!included_packages.empty()) RunPluginLoadStep([&] {
        for (const auto* entry : included_packages) {
            if (entry->MatchesManifestFile(entry->manifest_file))
                file_watcher_.ResetPackageBaseline(entry->package_root);
        }
    });
    UnloadIndices(unload_indices, false);
    if (!quarantined_plugins_.empty()) {
        exclude_quarantined();
        std::erase_if(rollback_candidates, [&](const auto& old) { return !affected.contains(old.id); });
        if (affected.empty() && rejected) return false;
    }
    for (const auto& id : affected) disabled_plugins_.erase(id);

    if (running) {
        for (const auto& id : affected) {
            const auto decision = decisions.find(id);
            if (decision == decisions.end() || decision->second.enabled || catalog.Find(id)) continue;
            if (const auto* entry = running->Find(id)) PublishInactive(*entry, "disabled", decision->second.reason);
        }
    }
    const abc::PluginDependencyPlan plan = abc::ResolvePluginDependencies(effective);
    std::vector<const abc::PluginCatalogEntry*> candidates;
    bool blocked = false;
    for (const auto& node : plan.nodes) {
        if (node.state == abc::PluginDependencyState::Ready || !affected.contains(node.id)) continue;
        if (const auto* entry = catalog.Find(node.id)) {
            const auto decision = decisions.find(node.id);
            if (decision != decisions.end() && !decision->second.enabled) {
                PublishInactive(*entry, "disabled", decision->second.reason);
            } else {
                PublishInactive(*entry, "dependency-blocked",
                    node.diagnostics.empty() ? "dependency plan is blocked" : node.diagnostics.front());
                blocked = true;
            }
        }
    }
    for (const std::string& id : plan.load_order) {
        if (!affected.contains(id)) continue;
        const auto* entry = restored_sources.contains(id) ? effective.Find(id) : catalog.Find(id);
        const auto decision = decisions.find(id);
        if (entry != nullptr && decision != decisions.end() && !decision->second.enabled) {
            PublishInactive(*entry, "disabled", decision->second.reason);
            continue;
        }
        if (entry) candidates.push_back(entry);
    }
    if (!LoadCandidates(candidates, restored_sources)) rejected = true;

    // Only a lost live generation can require rollback. A first activation
    // failure keeps its diagnostic and must not undo a working provider update.
    std::unordered_set<std::string> restore;
    const auto skip_restore = [&](const RollbackCandidate& candidate) {
        std::error_code error;
        if (!std::filesystem::exists(candidate.package_directory, error)) return true;
        const auto decision = decisions.find(candidate.id);
        if (decision != decisions.end()) return !decision->second.enabled;
        // A different ID may now own this directory. A disabled replacement
        // is a committed result, and an explicit veto on the retired ID still
        // applies if the new DLL fails to load.
        const auto& overrides = enablement_store_.State().plugins;
        const auto previous = overrides.find(candidate.id);
        if (previous != overrides.end() && !previous->second) return true;
        return std::ranges::any_of(disabled_plugins_, [&](const auto& item) {
            return item.second.package_directory == candidate.package_directory &&
                item.second.state == "disabled";
        });
    };
    for (const RollbackCandidate& candidate : rollback_candidates) {
        if (skip_restore(candidate)) {
            continue;
        }
        // The retiring ID need not reappear after a package replacement.
        // A failed activation has no live generation and still rolls back.
        const bool retired = !decisions.contains(candidate.id);
        const bool active = std::any_of(plugins_.begin(), plugins_.end(), [&](const auto& plugin) {
            return plugin->view.id == candidate.id ||
                (retired && plugin->view.package_directory == candidate.package_directory);
        });
        if (!active) restore.insert(candidate.id);
    }

    if (!restore.empty()) {
        // Preserve every successful activation, as in LoadAll. A failed
        // package can only restore its own shadow, subject to the providers
        // that actually started. Do not downgrade another live package to
        // satisfy a retired manifest.
        exclude_quarantined();
        // A rejected manifest may have been the only reason for starting a
        // default-off provider. Resolve with the previous manifests so shared
        // providers and explicit activations stay live across the rollback.
        if (!enablement_store_.State().default_enabled) {
            auto entries = effective.Entries();
            for (auto& entry : entries) {
                const auto old = std::ranges::find(rollback_candidates, entry.package_root,
                    &RollbackCandidate::package_directory);
                if (old != rollback_candidates.end() && restore.contains(old->id))
                    entry.manifest = old->shadow_generation.manifest;
            }
            const auto retained = enablement_store_.Resolve(abc::PluginCatalogSnapshot(std::move(entries)));
            std::vector<std::size_t> unused;
            for (std::size_t i = 0; i < plugins_.size(); ++i) {
                const auto& id = plugins_[i]->view.id;
                if (active_ids.contains(id) || !affected.contains(id)) continue;
                const auto choice = retained.find(id);
                if (choice != retained.end() && !choice->second.configured && !choice->second.enabled)
                    unused.push_back(i);
            }
            if (!unused.empty()) {
                std::vector<std::string> stopped;
                for (const auto i : unused) stopped.push_back(plugins_[i]->view.id);
                UnloadIndices(unused);
                exclude_quarantined();
                for (const auto& id : stopped) {
                    if (const auto* entry = catalog.Find(id))
                        PublishInactive(*entry, "disabled", retained.at(id).reason);
                }
            }
        }
        std::string rollback_packages;
        bool rollback_ok = true;
        for (const RollbackCandidate& candidate : rollback_candidates) {
            if (!affected.contains(candidate.id) || !restore.contains(candidate.id) || skip_restore(candidate)) {
                RunPluginLoadStep([&] { shadow_store_->Retire(candidate.shadow_generation); });
                continue;
            }
            if (!rollback_packages.empty()) rollback_packages += ',';
            rollback_packages += Utf8(candidate.package_directory.filename());
            ActivationFailure failure;
            if (LoadBinary(candidate.source, candidate.shadow_generation.entry_file,
                    candidate.package_directory, candidate.shadow_generation, &failure)) {
                plugins_.back()->view.restored_after_failed_reload = true;
                // A rejected rename can publish the replacement under a
                // different ID. A restored package owns just one catalog row.
                std::erase_if(disabled_plugins_, [&](const auto& item) {
                    return item.first == candidate.id || item.second.package_directory == candidate.package_directory;
                });
            } else {
                rollback_ok = false;
                // Keep the installed package's load error when only its old
                // shadow has incompatible requirements.
                if (failure.dependency_blocked && disabled_plugins_.contains(candidate.id)) continue;
                if (const auto* entry = catalog.Find(candidate.id)) {
                    PublishInactive(*entry, failure.dependency_blocked ? "dependency-blocked" : "faulted",
                        std::move(failure.message));
                }
            }
        }
        // A restored provider can unblock a new install later in load order.
        for (const auto* entry : candidates) {
            const auto& id = entry->manifest->id;
            if (active_ids.contains(id) || !affected.contains(id)) continue;
            const auto pending = disabled_plugins_.find(id);
            if (pending == disabled_plugins_.end() || pending->second.state != "dependency-blocked") continue;
            if (std::ranges::find(deferred_package_changes_, Utf8(entry->package_root.filename())) !=
                deferred_package_changes_.end()) continue;
            std::string reason;
            if (!CheckProviders(*entry->manifest, reason)) {
                PublishInactive(*entry, "dependency-blocked", std::move(reason));
                continue;
            }
            if (LoadCandidates({entry})) disabled_plugins_.erase(id);
        }
        if (!rollback_packages.empty()) {
            Log(rollback_ok ? abi::kCORE_LOG_LEVEL_V1_WARNING : abi::kCORE_LOG_LEVEL_V1_ERROR,
                std::string(rollback_ok ? "plugin package reload rolled back: "
                                        : "plugin package rollback failed: ") + rollback_packages);
        }
        return false;
    }

    if (!rollback_candidates.empty()) {
        RunPluginLoadStep([&] {
            for (const RollbackCandidate& candidate : rollback_candidates) {
                shadow_store_->Retire(candidate.shadow_generation);
            }
        });
    }
    if (blocked) {
        Log(abi::kCORE_LOG_LEVEL_V1_WARNING, "plugin package change blocked by dependencies: " + summary);
        return false;
    }
    if (!rejected) Log(abi::kCORE_LOG_LEVEL_V1_INFO, "plugin package change applied: " + summary);
    return !rejected;
}

void PluginManager::PollForChanges() {
    std::vector<std::string> changed;
    if (file_watcher_.HasChanges()) {
        RunPluginLoadStep([&] { changed = file_watcher_.TakeChanges(); });
    }
    const auto now = GetTickCount64();
    if (now >= next_periodic_maintenance_ms_.load(std::memory_order_relaxed)) {
        for (const auto& name : deferred_package_changes_) {
            if (HasGeneration(plugins_, name)) continue;
            const auto path = plugin_directory_ / std::u8string(name.begin(), name.end());
            RunPluginLoadStep([&] {
                if (!detail::PluginPublicationBusy(path)) {
                    file_watcher_.ResetPackageBaseline(path);
                    changed.push_back(name);
                }
            });
        }
        for (const auto& plugin : plugins_) {
            if (!plugin->publication_retry_ms || now < plugin->publication_retry_ms) continue;
            const auto& path = plugin->view.package_directory;
            const auto package = Utf8(path.filename());
            if (std::ranges::find(changed, package) != changed.end()) continue;
            // A long write need not rediscover the entire catalog or produce
            // another rejection at each maintenance deadline.
            bool locked{};
            RunPluginLoadStep([&] {
                const auto& provider = plugin->pending_provider;
                locked = detail::PluginPublicationBusy(provider.empty() ? path : provider);
                if (!locked && !provider.empty()) file_watcher_.ResetPackageBaseline(provider);
                // The final write can still be settling in the watcher. Consume
                // it before discovery so edits made during activation survive.
                if (!locked) file_watcher_.ResetPackageBaseline(path);
            });
            if (locked) plugin->publication_retry_ms = now + kPublicationRetryMs;
            else changed.push_back(package);
        }
    }
    if (!changed.empty()) {
        // Retry deferred watcher updates only after another filesystem change.
        changed.insert(changed.end(), deferred_package_changes_.begin(), deferred_package_changes_.end());
        deferred_package_changes_.clear();
        std::sort(changed.begin(), changed.end());
        changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
        static_cast<void>(ReloadPackages(changed));
    } else if (now >= next_periodic_maintenance_ms_.load(std::memory_order_acquire)) {
        ApplyQueuedEnablementReload();
    }
}

void PluginManager::QueueEnablementReload() noexcept {
    pending_enablement_reload_.store(true, std::memory_order_release);
    next_periodic_maintenance_ms_.store(0, std::memory_order_release);
}

std::optional<abc::PluginEnablementStore> PluginManager::ReadEnablementChange() {
    auto incoming = EnablementFor(root_);
    std::string error;
    if (!LoadPublishedEnablement(root_, incoming, pending_enablement_reload_,
            next_periodic_maintenance_ms_, error)) {
        if (!error.empty()) Log(abi::kCORE_LOG_LEVEL_V1_ERROR, "plugin enablement reload failed: " + error);
        return std::nullopt;
    }
    // An atomic save also notifies our own watcher. Do not rediscover packages
    // or rerun a failed on_load when the effective document did not change.
    const auto& previous = enablement_store_.State();
    const auto& next = incoming.State();
    if (next.default_enabled == previous.default_enabled && next.plugins == previous.plugins)
        return std::nullopt;
    return incoming;
}

void PluginManager::ApplyQueuedEnablementReload() {
    if (!ConsumeEnablementWake(pending_enablement_reload_, next_periodic_maintenance_ms_,
            plugins_, deferred_package_changes_)) return;
    abc::PluginCatalogSnapshot catalog;
    bool changed{};
    RunPluginLoadStep([&] {
        auto incoming = ReadEnablementChange();
        if (!incoming) return;
        // A failed read has not applied the edit. Keep the last published
        // state so a subsequent notification for the same edit can retry.
        catalog = catalog_reader_.Read(plugin_directory_, host_options_.load_policy);
        enablement_store_ = std::move(*incoming);
        changed = true;
    });
    if (!changed) return;
    const bool reconciled = ReconcileEnablement(catalog);
    Log(reconciled ? abi::kCORE_LOG_LEVEL_V1_INFO : abi::kCORE_LOG_LEVEL_V1_WARNING,
        std::string("plugin enablement config applied: reconciliation=") +
            (reconciled ? "succeeded" : "failed"));
}

void PluginManager::Draw(void* imgui_context, const bool persistent_overlays_only) {
    g_draw_calls.fetch_add(1, std::memory_order_relaxed);
    // Yielded lifecycle steps leave the loaded list stable. Keep unrelated
    // windows in every frame; startup state and generation leases below exclude
    // plugins that are still activating or already stopping.
    (void)imgui_context;
    const ScopedLogThreadDomain log_domain(abc::LogThreadDomain::Render);
    const auto invoke_render_callback = [&](LoadedPlugin& plugin,
                                            const abi::PluginRenderCallbackV1 callback,
                                            const PluginCallbackEvidenceKind kind,
                                            const bool allow_close,
                                            const bool overlay_only) {
        ScopedPluginCallback callback_scope(
            plugin.scope, plugin.view.generation, false);
        if (!callback_scope.EnterFrame()) return false;
        const auto started = std::chrono::steady_clock::now();
        bool fault{};
        plugin.ui_proxy_context.close_requested = false;
        plugin.ui_proxy_context.overlay_only = overlay_only;
        try {
            callback(
                plugin.plugin_context,
                    &plugin.ui_proxy);
            if (allow_close && plugin.ui_proxy_context.close_requested) {
                plugin.view.visible = false;
                plugin.reconciled_window_generation.store(0, std::memory_order_release);
                if (ui_resources_->WindowGroupState(plugin.scope).window_count == 0) {
                    SetPersistentPluginWindowVisibility(plugin.view.id, false);
                }
            }
        } catch (...) {
            fault = true;
            plugin.view.status_reason =
                kind == PluginCallbackEvidenceKind::Overlay
                    ? "Overlay callback raised an exception"
                    : "Draw callback raised an exception";
        }
        const bool ui_stack_fault = RecoverPluginUiStack(
            plugin.ui_proxy_context, plugin.service_context);
        plugin.ui_proxy_context.overlay_only = false;
        if (ui_stack_fault) {
            fault = true;
            plugin.view.status_reason =
                "Render callback left the UI stack unbalanced";
        }
        if (fault) plugin.MarkFaulted();
        const auto end = MonitorClock::now();
        const double elapsed = std::chrono::duration<double, std::milli>(end - started).count();
        CallbackMetrics& metrics = kind == PluginCallbackEvidenceKind::Overlay
            ? plugin.overlay_metrics : plugin.draw_metrics;
        metrics.Record(elapsed, fault, callback_budgets_.draw_slow_milliseconds, end);
        if (callback_evidence_observer_) {
            try {
                callback_evidence_observer_({
                    kind,
                    plugin.view.id,
                    plugin.view.generation,
                    GetCurrentThreadId(),
                    elapsed * 1000.0,
                    fault});
            } catch (...) {
            }
        }
        if (fault) {
            Log(
                abi::kCORE_LOG_LEVEL_V1_ERROR,
                std::string(ui_stack_fault
                                ? "unbalanced UI stack: "
                                : kind == PluginCallbackEvidenceKind::Overlay
                                    ? "exception in ABI v1 overlay: "
                                    : "exception in ABI v1 draw: ") +
                    plugin.view.id);
        }
        return !fault;
    };

    for (const auto& plugin : plugins_) {
        ReconcileWindowVisibility(*plugin);
        if (persistent_overlays_only &&
            !plugin->service_context.capabilities.HasCapability("ui-overlay-persistent")) continue;
        if (plugin->faulted || !plugin->started || ui_service_ == nullptr)
            continue;

#if ABC_SDK_HAS_PLUGIN_OVERLAY
        constexpr std::size_t overlay_field_size =
            offsetof(abi::PluginDescriptorV1, on_overlay) +
            sizeof(plugin->descriptor_v1.on_overlay);
        const bool has_overlay =
            plugin->descriptor_v1.struct_size >= overlay_field_size &&
            plugin->descriptor_v1.on_overlay != nullptr;
        if (has_overlay) {
            const bool rendered = invoke_render_callback(
                *plugin, plugin->descriptor_v1.on_overlay,
                PluginCallbackEvidenceKind::Overlay, false, true);
            ReconcileWindowVisibility(*plugin);
            if (!rendered) continue;
        }
#else
        const bool has_overlay = false;
#endif
        auto& proxy = plugin->ui_proxy_context;
        proxy.persistent_only = persistent_overlays_only;
        if (!persistent_overlays_only || !plugin->view.visible) proxy.presented = {};
        const bool overlay_only =
            (persistent_overlays_only && !proxy.presented) || !plugin->view.visible;
        const bool draw_hidden_overlay =
            overlay_only && !has_overlay &&
            plugin->service_context.capabilities.HasCapability("ui-overlay");
        if (plugin->faulted ||
            (overlay_only && !draw_hidden_overlay) ||
            plugin->descriptor_v1.on_draw == nullptr)
            continue;
        static_cast<void>(invoke_render_callback(
            *plugin, plugin->descriptor_v1.on_draw,
            PluginCallbackEvidenceKind::Draw, !overlay_only, overlay_only));
        ReconcileWindowVisibility(*plugin);
    }
}

bool PluginManager::HasHiddenRenderWork() const noexcept {
    for (const auto& plugin : plugins_) {
        if (!plugin || plugin->faulted || !plugin->started || !ui_service_) continue;
        if (!plugin->service_context.capabilities.HasCapability("ui-overlay-persistent")) continue;
#if ABC_SDK_HAS_PLUGIN_OVERLAY
        constexpr auto overlay_size = offsetof(abi::PluginDescriptorV1, on_overlay) +
            sizeof(abi::PluginDescriptorV1::on_overlay);
        if (plugin->descriptor_v1.struct_size >= overlay_size && plugin->descriptor_v1.on_overlay)
            return true;
#endif
        if (plugin->descriptor_v1.on_draw &&
            plugin->service_context.capabilities.HasCapability("ui-overlay")) return true;
    }
    return false;
}

void PluginManager::SetImGuiContext(void* imgui_context) noexcept {
    imgui_context_ = imgui_context;
}

bool PluginManager::BindUiService(const abi::UiServiceV1* service) noexcept {
    ui_service_ = service;
    first_generation_with_ui_ = next_plugin_generation_;
    bool waiting = false;
    for (const auto& plugin : plugins_) {
        plugin->ui_proxy_context.service = service;
        plugin->ui_proxy = MakeUiProxy(&plugin->ui_proxy_context);
        waiting |= plugin->Waiting();
    }
    return waiting;
}

void PluginManager::SetUiService(const abi::UiServiceV1* service, UiActivation activation) {
    if (!HasUiServiceV1Prefix(service)) service = nullptr;
    // A yielded Load/Start may still be reading its proxy and its generation
    // still appears to be waiting. Do not replace the table or re-enter it.
    if (service && PluginLoadStepInProgress()) {
        pending_ui_service_.store(service, std::memory_order_release);
        return;
    }
    const bool waiting = BindUiService(service);
    if (!service || activation == UiActivation::OnMaintenance) {
        pending_ui_service_.store(waiting ? service : nullptr, std::memory_order_release);
        return;
    }
    pending_ui_service_.store(nullptr, std::memory_order_release);
    observed_adapter_service_revision_.store(ExtensionsRevision(), std::memory_order_release);
    RetryWaitingPlugins(next_plugin_generation_);
}

void PluginManager::PublishInputFrame(
    const abc::InputFrameState& frame, const abc::InputUiCaptureState capture) {
    static_cast<void>(input_service_->AdvanceFrame(frame, capture));
}

void PluginManager::PublishUiCapture(const abc::InputUiCaptureState capture) {
    static_cast<void>(input_service_->RecordUiCapture(capture));
}
bool PluginManager::ConsumesGameKey(abc::InputKey key,abc::InputModifierMask modifiers,abc::InputUiCaptureState capture) const noexcept {
    try { return input_service_->ConsumesGameKey(key,modifiers,capture); } catch (...) { return false; }
}

void PluginManager::ResetInput(const abc::InputResetReason reason) noexcept {
    try {
        static_cast<void>(input_service_->Reset(reason));
    } catch (...) {
    }
}

void PluginManager::OnUiDeviceLost() noexcept {
    try {
        last_prepared_ui_generation_ = 0;
        std::shared_ptr<abc::UiResourceRenderBackend> backend;
        {
            std::scoped_lock lock(ui_resource_backend_mutex_);
            backend = ui_resource_render_backend_;
        }
        if (backend != nullptr) backend->OnDeviceLost();
        static_cast<void>(ui_resources_->InvalidateDeviceResources());
        static_cast<void>(input_service_->OnDeviceReset());
    } catch (...) {
    }
}

bool PluginManager::OnUiDeviceRebuilt() noexcept {
    try {
        last_prepared_ui_generation_ = 0;
        const std::uint64_t generation = ui_resources_->DeviceGeneration();
        if (!ui_resources_->RebuildDeviceResources(generation)) return false;
        std::shared_ptr<abc::UiResourceRenderBackend> backend;
        {
            std::scoped_lock lock(ui_resource_backend_mutex_);
            backend = ui_resource_render_backend_;
        }
        return backend == nullptr || backend->OnDeviceRebuilt(generation);
    } catch (...) {
        return false;
    }
}

void PluginManager::SetUiResourceRenderBackend(
    std::shared_ptr<abc::UiResourceRenderBackend> backend) noexcept {
    try {
        std::scoped_lock lock(ui_resource_backend_mutex_);
        ui_resource_render_backend_ = std::move(backend);
        last_prepared_ui_generation_ = 0;
    } catch (...) {
    }
}

bool PluginManager::ReadUiTexture(const std::shared_ptr<abc::PluginScope>& scope,
    abc::UiResourceHandle handle,std::span<std::uint8_t> destination) noexcept {
    try {
        std::shared_ptr<abc::UiResourceRenderBackend> backend;
        { std::scoped_lock lock(ui_resource_backend_mutex_); backend = ui_resource_render_backend_; }
        return backend && backend->ReadTexture(*ui_resources_,scope,handle,destination);
    } catch (...) { return false; }
}

void PluginManager::PrepareUiResources() noexcept {
    try {
        std::shared_ptr<abc::UiResourceRenderBackend> backend;
        {
            std::scoped_lock lock(ui_resource_backend_mutex_);
            backend = ui_resource_render_backend_;
        }
        if (backend == nullptr) return;
        backend->CollectGarbage(*ui_resources_);
        const std::uint64_t before_gen = ui_resources_->ResourceMutationGeneration();
        const std::uint64_t plugins_gen = plugins_generation_.load(std::memory_order_acquire);
        if (before_gen != 0 && before_gen == last_prepared_ui_generation_ &&
            plugins_gen == last_prepared_plugins_generation_ &&
            backend.get() == last_prepared_ui_backend_) {
            backend->CommitFontAtlas(*ui_resources_);
            return;
        }
        const std::uint64_t device_gen = ui_resources_->DeviceGeneration();
        const bool prepare_fonts = backend->SupportsFontAtlas();
        bool all_settled = true;
        for (const auto& plugin : plugins_) {
            if (plugin == nullptr || plugin->scope == nullptr) continue;
            for (const abc::UiResourceSnapshot& resource :
                 ui_resources_->Resources(plugin->scope)) {
                if (prepare_fonts && resource.kind == abc::UiResourceKind::Font &&
                    resource.state != abc::UiResourceState::Failed) {
                    backend->PrepareFont(*ui_resources_, plugin->scope, resource.handle);
                    if (resource.state != abc::UiResourceState::Ready ||
                        resource.device_generation != device_gen) {
                        all_settled = false;
                    }
                } else if (resource.kind == abc::UiResourceKind::Texture &&
                           resource.state != abc::UiResourceState::Failed) {
                    backend->PrepareTexture(*ui_resources_, plugin->scope, resource.handle);
                    if (resource.state != abc::UiResourceState::Ready ||
                        resource.device_generation != device_gen) {
                        all_settled = false;
                    }
                }
            }
        }
        backend->CommitFontAtlas(*ui_resources_);
        if (all_settled && ui_resources_->ResourceMutationGeneration() == before_gen) {
            last_prepared_ui_generation_ = before_gen;
            last_prepared_plugins_generation_ = plugins_gen;
            last_prepared_ui_backend_ = backend.get();
        }
    } catch (...) {
    }
}

void PluginManager::PrepareUiTexture(
    const std::shared_ptr<abc::PluginScope>& scope,
    const abc::UiResourceHandle handle) noexcept {
    if (scope == nullptr || !handle) return;
    try {
        std::shared_ptr<abc::UiResourceRenderBackend> backend;
        {
            std::scoped_lock lock(ui_resource_backend_mutex_);
            backend = ui_resource_render_backend_;
        }
        if (backend == nullptr) return;
        const auto resource = ui_resources_->ResourceState(scope, handle);
        if (!resource || resource->kind != abc::UiResourceKind::Texture ||
            resource->state == abc::UiResourceState::Failed ||
            resource->state == abc::UiResourceState::Revoked) {
            return;
        }
        backend->PrepareTexture(*ui_resources_, scope, handle);
    } catch (...) {
    }
}

bool PluginManager::QueueUiFontLoad(
    const std::shared_ptr<abc::PluginScope>& scope,
    const abc::UiResourceHandle handle) noexcept {
    if (scope == nullptr || !handle || !ui_resource_worker_dispatcher_) return false;

    const std::shared_ptr<abc::IPluginUiResourceRegistry> registry = ui_resources_;
    const auto resource = registry->ResourceState(scope, handle);
    if (!resource || resource->kind != abc::UiResourceKind::Font || resource->resource_id == 0 ||
        resource->state == abc::UiResourceState::Failed ||
        resource->state == abc::UiResourceState::Revoked) {
        return false;
    }

    const std::shared_ptr<UiResourceWorkerGate> gate = ui_resource_worker_gate_;
    if (gate == nullptr) return false;
    const std::uint64_t resource_id = resource->resource_id;
    try {
        std::scoped_lock lock(gate->mutex);
        const auto pending = gate->pending_resources.find(resource_id);
        if (pending != gate->pending_resources.end()) {
            AddUiResourceWorkerCandidate(
                pending->second, {scope, handle, abc::UiResourceKind::Font});
            return true;
        }
    } catch (...) {
        return false;
    }
    // A source payload is already staged, or the resource has reached a state
    // owned by the render backend. Neither case needs another Worker read.
    if (resource->state != abc::UiResourceState::Queued || resource->staged_bytes != 0 ||
        resource->reserved_staging_bytes != 0) {
        return true;
    }

    std::shared_ptr<UiResourceWorkerGateLease> worker_gate;
    try {
        worker_gate = std::make_shared<UiResourceWorkerGateLease>(
            registry, gate, resource_id, abc::UiResourceKind::Font);
        std::scoped_lock lock(gate->mutex);
        auto [pending, inserted] = gate->pending_resources.try_emplace(
            resource_id,
            std::vector<UiResourceWorkerGate::Pending>{
                {scope, handle, abc::UiResourceKind::Font}});
        if (!inserted) {
            AddUiResourceWorkerCandidate(
                pending->second, {scope, handle, abc::UiResourceKind::Font});
            return true;
        }
        worker_gate->Activate();
    } catch (...) {
        return false;
    }

    try {
        const std::string owner = scope->Owner();
        const std::uint64_t generation = scope->Generation();
        if (!ui_resource_worker_dispatcher_(
            owner, generation,
            [registry, worker_gate, resource_id, ui_services = ui_services_] {
                try {
                    const auto pending = worker_gate->CurrentLive();
                    if (!pending || pending->kind != abc::UiResourceKind::Font) {
                        worker_gate->Complete();
                        return;
                    }
                    const auto lease = pending->scope->AcquireCallback(pending->scope->Generation());
                    if (!lease) {
                        worker_gate->Complete();
                        return;
                    }
                    const auto state = registry->ResourceState(pending->scope, pending->handle);
                    if (!state || state->kind != abc::UiResourceKind::Font ||
                        state->resource_id != resource_id ||
                        state->state != abc::UiResourceState::Queued || state->staged_bytes != 0) {
                        worker_gate->Complete();
                        return;
                    }
                    const auto request = registry->FontRequest(pending->scope, pending->handle);
                    if (!request) {
                        worker_gate->Fail();
                        return;
                    }

                    const auto read_target = worker_gate->CurrentLive();
                    if (!read_target) {
                        worker_gate->Complete();
                        return;
                    }
                    UiResourceWorkerStagingAdmission read_admission{*registry, *worker_gate, *read_target};
                    abc::UiResourceReadResult read = ReadPackageResourceBytes(
                        ui_services, *request,
                        abc::kDefaultUiResourceEncodedByteLimit, read_admission.Callback());
                    if (!read) {
                        worker_gate->Fail();
                        return;
                    }
                    const auto current = worker_gate->CurrentLive();
                    if (!current || !registry->SetFontData(
                            current->scope, current->handle, std::move(read.bytes))) {
                        worker_gate->Fail();
                        return;
                    }
                    worker_gate->Complete();
                } catch (...) {
                    worker_gate->Fail();
                }
            })) {
            worker_gate->Fail();
            return false;
        }
    } catch (...) {
        worker_gate->Fail();
        return false;
    }
    return true;
}

bool PluginManager::QueueUiTextureLoad(
    const std::shared_ptr<abc::PluginScope>& scope,
    const abc::UiResourceHandle handle) noexcept {
    if (scope == nullptr || !handle || !ui_resource_worker_dispatcher_) return false;

    const std::shared_ptr<abc::IPluginUiResourceRegistry> registry = ui_resources_;
    const auto resource = registry->ResourceState(scope, handle);
    if (!resource || resource->kind != abc::UiResourceKind::Texture || resource->resource_id == 0 ||
        resource->state == abc::UiResourceState::Failed ||
        resource->state == abc::UiResourceState::Revoked) {
        return false;
    }

    const std::shared_ptr<UiResourceWorkerGate> gate = ui_resource_worker_gate_;
    if (gate == nullptr) return false;
    const std::uint64_t resource_id = resource->resource_id;
    try {
        std::scoped_lock lock(gate->mutex);
        const auto pending = gate->pending_resources.find(resource_id);
        if (pending != gate->pending_resources.end()) {
            AddUiResourceWorkerCandidate(
                pending->second, {scope, handle, abc::UiResourceKind::Texture});
            return true;
        }
    } catch (...) {
        return false;
    }
    // Raw RGBA input and a completed decode are already render-ready payloads.
    // Device recovery uploads the cached pixels again without a Worker decode.
    if (resource->state != abc::UiResourceState::Queued ||
        (resource->texture_format == abc::UiTextureFormat::Rgba8 &&
         resource->staged_bytes != 0) ||
        resource->reserved_staging_bytes != 0) {
        return true;
    }

    std::shared_ptr<UiResourceWorkerGateLease> worker_gate;
    try {
        worker_gate = std::make_shared<UiResourceWorkerGateLease>(
            registry, gate, resource_id, abc::UiResourceKind::Texture);
        std::scoped_lock lock(gate->mutex);
        auto [pending, inserted] = gate->pending_resources.try_emplace(
            resource_id,
            std::vector<UiResourceWorkerGate::Pending>{
                {scope, handle, abc::UiResourceKind::Texture}});
        if (!inserted) {
            AddUiResourceWorkerCandidate(
                pending->second, {scope, handle, abc::UiResourceKind::Texture});
            return true;
        }
        worker_gate->Activate();
    } catch (...) {
        return false;
    }

    try {
        const std::string owner = scope->Owner();
        const std::uint64_t generation = scope->Generation();
        if (!ui_resource_worker_dispatcher_(
            owner, generation,
            [registry, worker_gate, resource_id, ui_services = ui_services_] {
                try {
                    const auto pending = worker_gate->CurrentLive();
                    if (!pending || pending->kind != abc::UiResourceKind::Texture) {
                        worker_gate->Complete();
                        return;
                    }
                    const auto lease = pending->scope->AcquireCallback(pending->scope->Generation());
                    if (!lease) {
                        worker_gate->Complete();
                        return;
                    }
                    const auto state = registry->ResourceState(pending->scope, pending->handle);
                    if (!state || state->kind != abc::UiResourceKind::Texture ||
                        state->resource_id != resource_id ||
                        state->state != abc::UiResourceState::Queued ||
                        (state->texture_format == abc::UiTextureFormat::Rgba8 &&
                         state->staged_bytes != 0)) {
                        worker_gate->Complete();
                        return;
                    }
                    const auto reservation_target = worker_gate->CurrentLive();
                    if (!reservation_target) {
                        worker_gate->Complete();
                        return;
                    }
                    if (state->staged_bytes != 0 && !registry->ReserveResourceStaging(
                            reservation_target->scope, reservation_target->handle,
                            state->staged_bytes)) {
                        worker_gate->Fail();
                        return;
                    }
                    auto request = registry->TextureRequest(
                        reservation_target->scope, reservation_target->handle);
                    if (!request || request->format != abc::UiTextureFormat::Auto) {
                        worker_gate->Fail();
                        return;
                    }

                    std::vector<std::uint8_t> encoded = std::move(request->encoded_bytes);
                    if (encoded.empty()) {
                        const auto read_target = worker_gate->CurrentLive();
                        if (!read_target) {
                            worker_gate->Complete();
                            return;
                        }
                        UiResourceWorkerStagingAdmission read_admission{*registry, *worker_gate, *read_target};
                        abc::UiResourceReadResult read = ReadPackageResourceBytes(
                            ui_services, *request,
                            abc::kDefaultUiResourceEncodedByteLimit, read_admission.Callback());
                        if (!read) {
                            worker_gate->Fail();
                            return;
                        }
                        encoded = std::move(read.bytes);
                    }

                    const auto decode_target = worker_gate->CurrentLive();
                    if (!decode_target) {
                        worker_gate->Complete();
                        return;
                    }
                    UiResourceWorkerStagingAdmission decode_admission{
                        *registry, *worker_gate, *decode_target, encoded.size()};
                    abc::UiImageDecodeResult decoded = ui_services.decode_image(
                        encoded, abc::UiImageDecodeLimits{}, decode_admission.Callback());
                    if (!decoded) {
                        worker_gate->Fail();
                        return;
                    }
                    const auto current = worker_gate->CurrentLive();
                    if (!current || !registry->SetTextureData(
                            current->scope, current->handle, std::move(decoded.image.pixels),
                            abc::UiTextureFormat::Rgba8,
                            decoded.image.width, decoded.image.height)) {
                        worker_gate->Fail();
                        return;
                    }
                    worker_gate->Complete();
                } catch (...) {
                    worker_gate->Fail();
                }
            })) {
            worker_gate->Fail();
            return false;
        }
    } catch (...) {
        worker_gate->Fail();
        return false;
    }
    return true;
}

bool PluginManager::PushUiFont(
    const std::shared_ptr<abc::PluginScope>& scope,
    const abc::UiResourceHandle handle) noexcept {
    try {
        std::shared_ptr<abc::UiResourceRenderBackend> backend;
        {
            std::scoped_lock lock(ui_resource_backend_mutex_);
            backend = ui_resource_render_backend_;
        }
        return backend != nullptr && backend->PushFont(*ui_resources_, scope, handle);
    } catch (...) {
        return false;
    }
}

bool PluginManager::PopUiFont() noexcept {
    try {
        std::shared_ptr<abc::UiResourceRenderBackend> backend;
        {
            std::scoped_lock lock(ui_resource_backend_mutex_);
            backend = ui_resource_render_backend_;
        }
        return backend != nullptr && backend->PopFont();
    } catch (...) {
        return false;
    }
}

bool PluginManager::DrawUiTexture(
    const std::shared_ptr<abc::PluginScope>& scope,
    const abc::UiResourceHandle handle, const float width, const float height,
    const std::uint32_t tint_rgba) noexcept {
    try {
        std::shared_ptr<abc::UiResourceRenderBackend> backend;
        {
            std::scoped_lock lock(ui_resource_backend_mutex_);
            backend = ui_resource_render_backend_;
        }
        return backend != nullptr &&
            backend->DrawTexture(*ui_resources_, scope, handle, width, height, tint_rgba);
    } catch (...) {
        return false;
    }
}

bool PluginManager::DrawUiTextureEx(
    const std::shared_ptr<abc::PluginScope>& scope,
    const abc::UiResourceHandle handle,
    const abc::UiTextureDrawRequest& request) noexcept {
    try {
        std::shared_ptr<abc::UiResourceRenderBackend> backend;
        {
            std::scoped_lock lock(ui_resource_backend_mutex_);
            backend = ui_resource_render_backend_;
        }
        return backend != nullptr &&
            backend->DrawTextureEx(*ui_resources_, scope, handle, request);
    } catch (...) {
        return false;
    }
}

PluginRuntimeDiagnosticsSnapshot PluginManager::DiagnosticsSnapshot() const {
    struct ServiceCandidate final {
        std::string_view id;
        std::uint32_t version{};
        bool published{};
    };

    PluginRuntimeDiagnosticsSnapshot snapshot;
    snapshot.plugins.reserve(
        plugins_.size() + quarantined_plugins_.size() + disabled_plugins_.size());
    const abc::IpcDiagnostics ipc_snapshot = ipc_registry_ == nullptr
        ? abc::IpcDiagnostics{} : ipc_registry_->Snapshot();
    snapshot.extension_services = ExtensionServices(&snapshot.extension_services_complete);

    const auto populate_platform_diagnostics =
        [this, &ipc_snapshot, &snapshot](const LoadedPlugin& plugin, PluginView& view) {
            PluginPlatformDiagnosticsView diagnostics;
            const abc::PluginCapabilityGrant& grant = plugin.service_context.capabilities;
            diagnostics.capability_enforced = grant.EnforcesRawMemoryCapabilities();
            diagnostics.capabilities = grant.Capabilities();

            const auto deny = [&](const std::string_view service,
                                  const abc::PluginServiceAuthorization authorization) {
                if (authorization.allowed) return;
                const std::string reason = authorization.required_capability.empty()
                    ? std::string(service) + ": no capability mapping is available"
                    : std::string(service) + ": required capability " +
                        std::string(authorization.required_capability) + " is not granted";
                if (std::find(
                        diagnostics.deny_reasons.begin(), diagnostics.deny_reasons.end(), reason) ==
                    diagnostics.deny_reasons.end()) {
                    diagnostics.deny_reasons.push_back(reason);
                }
            };
            const auto add_service = [&](const ServiceCandidate candidate) {
                const abc::PluginServiceAuthorization authorization =
                    grant.AuthorizeService(candidate.id);
                if (!authorization.allowed) {
                    deny(candidate.id, authorization);
                    return;
                }
                if (candidate.published && candidate.version != 0) {
                    diagnostics.services.push_back({std::string(candidate.id), candidate.version});
                }
            };

            const std::array platform_services{
                ServiceCandidate{abi::kCORE_SERVICE_V1_ID,
                    plugin.service_context.core.service_version, true},
                ServiceCandidate{abi::kPLUGIN_STATE_SERVICE_V1_ID,
                    plugin.service_context.plugin_state.service_version, true},
                ServiceCandidate{abi::kCONFIG_SERVICE_V1_ID,
                    plugin.service_context.config.service_version, true},
                ServiceCandidate{abi::kSTORAGE_SERVICE_V1_ID,
                    plugin.service_context.storage.service_version, true},
                ServiceCandidate{abi::kJSON_SERVICE_V1_ID,
                    plugin.service_context.json.service_version, true},
                ServiceCandidate{abi::kPROFILE_SERVICE_V1_ID,
                    plugin.service_context.profile.service_version, true},
                ServiceCandidate{abi::kRUNTIME_INFO_SERVICE_V1_ID,
                    plugin.service_context.runtime_info.service_version, true},
                ServiceCandidate{abi::kLOCALIZATION_SERVICE_V1_ID,
                    plugin.service_context.localization.service_version, true},
                ServiceCandidate{abi::kDIAGNOSTICS_SERVICE_V1_ID,
                    plugin.service_context.diagnostics.service_version, true},
                ServiceCandidate{abi::kSCHEDULER_SERVICE_V1_ID,
                    plugin.service_context.scheduler.service_version, true},
                ServiceCandidate{abi::kGAME_LIFECYCLE_SERVICE_V1_ID,
                    plugin.service_context.game_lifecycle.service_version, true},
                ServiceCandidate{abi::kIPC_SERVICE_V1_ID,
                    plugin.service_context.ipc_service.service_version, true},
                ServiceCandidate{abi::kCOMMANDS_SERVICE_V1_ID,
                    plugin.service_context.commands.service_version, true},
                ServiceCandidate{abi::kWEBSOCKET_SERVICE_V1_ID,
                    plugin.service_context.websocket.service_version, QueryWebSocketProvider(*this) != nullptr},
                ServiceCandidate{abi::kWEB_SERVICE_V1_ID,
                    plugin.service_context.web.service_version, QueryWebProvider() != nullptr},
                ServiceCandidate{abi::kNOTIFICATIONS_SERVICE_V1_ID,
                    plugin.service_context.notifications.service_version, true},
                ServiceCandidate{abi::kSIGNATURE_SERVICE_V1_ID,
                    plugin.service_context.signature_v3.service_version, true},
                ServiceCandidate{abi::kHOOK_SERVICE_V1_ID,
                    plugin.service_context.hook_v2.service_version, true},
                ServiceCandidate{abi::kPATCH_SERVICE_V1_ID,
                    plugin.service_context.patch.service_version, true},
                ServiceCandidate{abi::kUI_SERVICE_V1_ID,
                    plugin.service_context.ui == nullptr ? 0U : plugin.service_context.ui->service_version,
                    UiService() != nullptr},
                ServiceCandidate{abi::kWINDOW_SERVICE_V1_ID,
                    plugin.service_context.window.service_version, true},
                ServiceCandidate{abi::kFONT_SERVICE_V1_ID,
                    plugin.service_context.font.service_version, true},
                ServiceCandidate{abi::kTEXTURE_SERVICE_V1_ID,
                    plugin.service_context.texture.service_version, true},
#if ABC_SDK_HAS_GPU_TEXTURE
                ServiceCandidate{abi::kGPU_TEXTURE_SERVICE_V1_ID,
                    plugin.service_context.gpu_texture.service_version, true},
#endif
                ServiceCandidate{abi::kINPUT_SERVICE_V1_ID,
                    plugin.service_context.input_service.service_version, true},
#if ABC_SDK_HAS_MCP && ABC_ENABLE_MCP
                ServiceCandidate{abi::kMCP_SERVICE_V1_ID,plugin.service_context.mcp_service.service_version,true},
#endif
            };
            for (const ServiceCandidate candidate : platform_services) add_service(candidate);
            for (const auto& service : snapshot.extension_services) {
                // The scoped proxy is authoritative for provider readiness.
                if (service.id == abi::kWEBSOCKET_SERVICE_V1_ID) continue;
                add_service({service.id, service.version, service.published});
            }
            std::sort(
                diagnostics.services.begin(), diagnostics.services.end(),
                [](const PluginServiceVersionView& left, const PluginServiceVersionView& right) {
                    return left.id < right.id;
                });
            diagnostics.services.erase(
                std::unique(
                    diagnostics.services.begin(), diagnostics.services.end(),
                    [](const PluginServiceVersionView& left, const PluginServiceVersionView& right) {
                        return left.id == right.id;
                    }),
                diagnostics.services.end());

            if (plugin.scope != nullptr) {
                const std::vector<abc::PluginResourceRecord> resources =
                    plugin.scope->Resources();
                diagnostics.resources.ledger_resources = resources.size();
                for (const auto& extension : host_options_.extensions) {
                    for (const auto kind : {abc::PluginResourceKind::Scene,
                            abc::PluginResourceKind::RuntimeSubscription,
                            abc::PluginResourceKind::MotionControl, abc::PluginResourceKind::MenuItem}) {
                        const auto name = extension->ResourceDiagnosticName(kind);
                        if (!name.empty()) diagnostics.resources.extension_counts.emplace_back(
                            name, std::count_if(resources.begin(), resources.end(),
                                [kind](const auto& resource) { return resource.kind == kind; }));
                    }
                }
                for (const abc::PluginResourceRecord& resource : resources) {
                    switch (resource.kind) {
                    case abc::PluginResourceKind::Window:
                        ++diagnostics.resources.windows;
                        break;
                    case abc::PluginResourceKind::Font:
                        ++diagnostics.resources.fonts;
                        break;
                    case abc::PluginResourceKind::Texture:
                        ++diagnostics.resources.textures;
                        break;
                    case abc::PluginResourceKind::Input:
                        ++diagnostics.resources.hotkeys;
                        break;
                    case abc::PluginResourceKind::Ipc:
                        ++diagnostics.resources.ipc_resources;
                        break;
                    case abc::PluginResourceKind::MenuItem:
#ifdef ABC_MENU_COUNT_FIELD
                        ++diagnostics.resources.ABC_MENU_COUNT_FIELD;
#endif
                        [[fallthrough]];
                    case abc::PluginResourceKind::Scene:
                    case abc::PluginResourceKind::RuntimeSubscription:
                    case abc::PluginResourceKind::MotionControl:
                        ++diagnostics.resources.extension_resources;
                        break;
                    default:
                        break;
                    }
                }
            }

            if (plugin.scope != nullptr && platform_services_ != nullptr) {
                const abc::ScopedPlatformDiagnosticsView scoped = platform_services_->Snapshot(
                    ScopedPlatformOwner(plugin.service_context));
                diagnostics.resources.configs = scoped.resources.configs;
                diagnostics.resources.self_tests = scoped.resources.self_tests;
                diagnostics.resources.tasks = scoped.resources.tasks;
                diagnostics.resources.commands = scoped.resources.commands;
                diagnostics.resources.notifications = scoped.resources.notifications;
                diagnostics.resources.hooks = scoped.resources.hooks;
                diagnostics.resources.patches = scoped.resources.patches;
                diagnostics.queued_tasks = scoped.queued_tasks;
                diagnostics.scoped_callbacks = {
                    scoped.callback_calls, scoped.callback_faults, scoped.slow_callbacks};
            }
            for (const abc::IpcEndpointDiagnostics& endpoint : ipc_snapshot.endpoints) {
                if (endpoint.provider == plugin.view.id || std::ranges::find(
                        endpoint.consumers, plugin.view.id) != endpoint.consumers.end()) {
                    diagnostics.ipc_endpoints.push_back(endpoint);
                }
            }
            view.platform_diagnostics = std::move(diagnostics);
        };

    const auto now = MonitorSecond(MonitorClock::now());
    const auto append_loaded = [&](const LoadedPlugin& plugin, const bool quarantined) {
        PluginView view = plugin.view;
        view.enabled = !quarantined;
        view.state = quarantined ? "quarantined"
            : plugin.faulted ? "faulted"
            : plugin.Waiting() ? "waiting-for-service"
            : (plugin.started ? "active" : "loaded");
        if (quarantined) {
            view.visible = false;
        } else if (plugin.Waiting()) {
            if (view.status_reason.empty()) view.status_reason = "required service is not ready";
        } else if (!plugin.faulted) {
            view.status_reason.clear();
        }
        view.update_metrics = plugin.update_metrics.View(now);
        view.draw_metrics = plugin.draw_metrics.View(now);
        view.overlay_metrics = plugin.overlay_metrics.View(now);
        populate_platform_diagnostics(plugin, view);
        {
            std::scoped_lock lock(plugin.service_context.log_mutex);
            for (auto second = now - 60; second < now; ++second)
                view.platform_diagnostics.logs_last_minute += plugin.service_context.log_activity.Read(second).count;
        }
        snapshot.plugins.push_back(std::move(view));
    };

    for (const auto& plugin : plugins_) append_loaded(*plugin, false);
    for (const auto& plugin : quarantined_plugins_) append_loaded(*plugin, true);
    for (const auto& [id, disabled] : disabled_plugins_) snapshot.plugins.push_back(disabled);
    std::sort(
        snapshot.plugins.begin(), snapshot.plugins.end(),
        [](const PluginView& left, const PluginView& right) { return left.id < right.id; });
    return snapshot;
}

std::vector<PluginView> PluginManager::Plugins() const {
    return DiagnosticsSnapshot().plugins;
}

std::vector<PluginView> PluginManager::PluginsSummary() const {
    std::vector<PluginView> rows;
    static_cast<void>(RefreshPluginsSummary(rows));
    return rows;
}

PluginSummaryChange PluginManager::RefreshPluginsSummary(std::vector<PluginView>& previous) const {
    // Compare the actual published fields. A failed callback or a service
    // becoming available can change the row without replacing the DLL.
    struct Row {
        const PluginView* view;
        std::string_view state;
        std::string_view reason;
        bool enabled;
        bool visible;
    };
    std::vector<Row> rows;
    rows.reserve(plugins_.size() + quarantined_plugins_.size() + disabled_plugins_.size());
    for (const auto& plugin : plugins_) {
        const auto& view = plugin->view;
        const char* state = plugin->faulted ? "faulted" : plugin->Waiting() ? "waiting-for-service"
            : plugin->started ? "active" : "loaded";
        std::string_view reason = view.status_reason;
        if (plugin->Waiting()) {
            if (reason.empty()) reason = "required service is not ready";
        } else if (!plugin->faulted) {
            reason = {};
        }
        rows.push_back({&view, state, reason, true, view.visible});
    }
    for (const auto& plugin : quarantined_plugins_) {
        const auto& view = plugin->view;
        rows.push_back({&view, "quarantined", view.status_reason, false, false});
    }
    for (const auto& [id, view] : disabled_plugins_)
        rows.push_back({&view, view.state, view.status_reason, view.enabled, view.visible});
    std::sort(rows.begin(), rows.end(),
        [](const Row& left, const Row& right) { return left.view->id < right.view->id; });
    if (std::ranges::equal(rows, previous, [](const Row& row, const PluginView& prior) {
            const auto& v = *row.view;
            return v.id == prior.id && v.generation == prior.generation && row.state == prior.state &&
                row.enabled == prior.enabled && row.reason == prior.status_reason &&
                v.visibility_control == prior.visibility_control &&
                v.restored_after_failed_reload == prior.restored_after_failed_reload &&
                v.name == prior.name && v.author == prior.author && v.version == prior.version &&
                v.source.native() == prior.source.native() &&
                v.package_directory.native() == prior.package_directory.native();
        })) {
        auto change = PluginSummaryChange::None;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (previous[i].visible == rows[i].visible) continue;
            previous[i].visible = rows[i].visible;
            change = PluginSummaryChange::Visibility;
        }
        return change;
    }
    std::vector<PluginView> result;
    result.reserve(rows.size());
    for (const auto& row : rows) {
        PluginView& view = result.emplace_back(*row.view);
        view.enabled = row.enabled;
        view.visible = row.visible;
        view.state = row.state;
        view.status_reason = row.reason;
    }
    previous = std::move(result);
    return PluginSummaryChange::Rows;
}

std::string PluginManager::DiagnosticsJson() const {
    const PluginRuntimeDiagnosticsSnapshot snapshot = DiagnosticsSnapshot();
    std::string output{"{\"schemaVersion\":" + std::to_string(snapshot.schema_version) +
        ",\"pump\":{\"gameUpdateCalls\":" + std::to_string(g_game_update_calls.load(std::memory_order_relaxed)) +
        ",\"gameUpdateTicks\":" + std::to_string(g_game_update_ticks.load(std::memory_order_relaxed)) +
        ",\"drawCalls\":" + std::to_string(g_draw_calls.load(std::memory_order_relaxed)) + "}" +
        ",\"plugins\":["};
    const auto append_strings = [&output](const std::vector<std::string>& values) {
        output.push_back('[');
        for (std::size_t index = 0; index < values.size(); ++index) {
            if (index != 0) output.push_back(',');
            output += json::Quote(values[index]);
        }
        output.push_back(']');
    };
    const auto callback_json = [](const CallbackMetricsView& metrics) {
        return nlohmann::json{
            {"calls", metrics.calls}, {"faults", metrics.faults},
            {"callsLastSecond", metrics.calls_last_second},
            {"msLastSecond", metrics.milliseconds_per_second.back()},
            {"meanMs", metrics.mean_milliseconds}, {"peakMs", metrics.peak_milliseconds},
            {"p50Ms", metrics.p50_milliseconds}, {"p95Ms", metrics.p95_milliseconds},
            {"p99Ms", metrics.p99_milliseconds}}.dump();
    };
    for (std::size_t index = 0; index < snapshot.plugins.size(); ++index) {
        if (index != 0) output.push_back(',');
        const PluginView& plugin = snapshot.plugins[index];
        const PluginPlatformDiagnosticsView& platform = plugin.platform_diagnostics;
        output += "{\"id\":" + json::Quote(plugin.id) +
            ",\"generation\":" + std::to_string(plugin.generation) +
            ",\"state\":" + json::Quote(plugin.state) +
            ",\"statusReason\":" + json::Quote(plugin.status_reason) +
            ",\"capabilityEnforced\":" +
                (platform.capability_enforced ? "true" : "false") +
            ",\"capabilities\":";
        append_strings(platform.capabilities);
        output += ",\"services\":[";
        for (std::size_t service_index = 0; service_index < platform.services.size(); ++service_index) {
            if (service_index != 0) output.push_back(',');
            const PluginServiceVersionView& service = platform.services[service_index];
            output += "{\"id\":" + json::Quote(service.id) +
                ",\"version\":" + std::to_string(service.version) + '}';
        }
        const PluginResourceCountsView& resources = platform.resources;
        std::string extension_counts;
        for (const auto& extension : host_options_.extensions) {
            for (const auto kind : {abc::PluginResourceKind::Scene,
                    abc::PluginResourceKind::RuntimeSubscription,
                    abc::PluginResourceKind::MotionControl, abc::PluginResourceKind::MenuItem}) {
                const auto name = extension->ResourceDiagnosticName(kind);
                if (name.empty()) continue;
                const auto found = std::find_if(resources.extension_counts.begin(),
                    resources.extension_counts.end(), [name](const auto& entry) { return entry.first == name; });
                const auto count = found == resources.extension_counts.end() ? 0 : found->second;
                extension_counts += "," + nlohmann::json(name).dump() + ":" + std::to_string(count);
            }
        }
        output += "],\"resources\":{\"ledger\":" +
            std::to_string(resources.ledger_resources) +
            ",\"configs\":" + std::to_string(resources.configs) +
            ",\"selfTests\":" + std::to_string(resources.self_tests) +
            ",\"tasks\":" + std::to_string(resources.tasks) +
            ",\"ipcResources\":" + std::to_string(resources.ipc_resources) +
            ",\"commands\":" + std::to_string(resources.commands) +
            ",\"notifications\":" + std::to_string(resources.notifications) +
            ",\"hooks\":" + std::to_string(resources.hooks) +
            ",\"patches\":" + std::to_string(resources.patches) +
            ",\"windows\":" + std::to_string(resources.windows) +
            ",\"fonts\":" + std::to_string(resources.fonts) +
            ",\"textures\":" + std::to_string(resources.textures) +
            ",\"hotkeys\":" + std::to_string(resources.hotkeys) +
            ",\"extensionResources\":" + std::to_string(resources.extension_resources) + extension_counts +
            "},\"queuedTasks\":" + std::to_string(platform.queued_tasks) +
            ",\"logsLastMinute\":" + std::to_string(platform.logs_last_minute) +
            ",\"callbacks\":{\"update\":" + callback_json(plugin.update_metrics) +
            ",\"draw\":" + callback_json(plugin.draw_metrics) +
            ",\"overlay\":" + callback_json(plugin.overlay_metrics) +
            ",\"updateSlow\":" +
                std::to_string(plugin.update_metrics.slow_calls) +
            ",\"drawSlow\":" + std::to_string(plugin.draw_metrics.slow_calls) +
            ",\"overlaySlow\":" + std::to_string(plugin.overlay_metrics.slow_calls) +
            ",\"scoped\":{\"calls\":" +
                std::to_string(platform.scoped_callbacks.calls) +
            ",\"faults\":" + std::to_string(platform.scoped_callbacks.faults) +
            ",\"slowCalls\":" + std::to_string(platform.scoped_callbacks.slow_calls) +
            "}},\"ipcEndpoints\":[";
        for (std::size_t ipc_index = 0; ipc_index < platform.ipc_endpoints.size(); ++ipc_index) {
            if (ipc_index != 0) output.push_back(',');
            const abc::IpcEndpointDiagnostics& endpoint = platform.ipc_endpoints[ipc_index];
            output += "{\"id\":" + json::Quote(endpoint.id) +
                ",\"provider\":" + json::Quote(endpoint.provider) +
                ",\"consumers\":";
            append_strings(endpoint.consumers);
            output += ",\"generation\":" + std::to_string(endpoint.generation) +
                ",\"major\":" + std::to_string(endpoint.major_version) +
                ",\"minor\":" + std::to_string(endpoint.minor_version) +
                ",\"requestSchema\":" + json::Quote(endpoint.request_schema_hash) +
                ",\"responseSchema\":" + json::Quote(endpoint.response_schema_hash) +
                ",\"eventSchema\":" + json::Quote(endpoint.event_schema_hash) +
                ",\"modes\":" + std::to_string(endpoint.modes) +
                ",\"affinity\":" + std::to_string(endpoint.affinity) +
                ",\"calls\":" + std::to_string(endpoint.calls) +
                ",\"failures\":" + std::to_string(endpoint.failures) +
                ",\"timeouts\":" + std::to_string(endpoint.timeouts) +
                ",\"events\":" + std::to_string(endpoint.events) +
                ",\"subscriptions\":" + std::to_string(endpoint.subscriptions) +
                ",\"pendingCalls\":" + std::to_string(endpoint.pending_calls) +
                ",\"p95Milliseconds\":" + std::to_string(endpoint.p95_milliseconds) + '}';
        }
        output += "],\"denyReasons\":";
        append_strings(platform.deny_reasons);
        output.push_back('}');
    }
    output += "]}";
    return output;
}

std::filesystem::path PluginManager::PackageDirectory(std::string_view plugin_id) const {
    const auto found = std::find_if(plugins_.begin(), plugins_.end(), [&](const auto& plugin) {
        return plugin->view.id == plugin_id;
    });
    return found == plugins_.end() ? std::filesystem::path{} : (*found)->view.package_directory;
}

bool PluginManager::SetVisible(std::string_view plugin_id, bool visible) {
    const auto found = std::find_if(plugins_.begin(), plugins_.end(), [&](const auto& plugin) {
        return plugin->view.id == plugin_id;
    });
    if (found == plugins_.end()) return false;
    auto callback = (*found)->scope != nullptr
        ? (*found)->scope->AcquireCallback((*found)->view.generation)
        : abc::PluginScope::CallbackLease{};
    if ((*found)->scope != nullptr && !callback) return false;
    ScopedPluginCallback callback_scope(
        (*found)->scope, (*found)->view.generation, false);
    const abc::UiWindowGroupState windows =
        ui_resources_->WindowGroupState((*found)->scope);
    if (windows.window_count != 0 &&
        !ui_resources_->SetWindowGroupOpen((*found)->scope, visible)) {
        return false;
    }
    if (windows.window_count == 0) {
        SetPersistentPluginWindowVisibility((*found)->view.id, visible);
    }
    (*found)->view.visible = visible;
    (*found)->ui_proxy_context.reopen_requested = visible;
    ReconcileWindowVisibility(*(*found));
    return (*found)->view.visibility_control;
}

ABC_NAMESPACE_END
