#include <abc/scoped_platform_services.hpp>
#if ABC_SDK_HAS_UE5
#include "camera_control.hpp"
#endif

#include <abc/hook_manager.hpp>
#include <abc/reliable_storage.hpp>
#include <abc/signature_updater.hpp>
#include <abc/brand_abi_aliases.hpp>
#include <abc/thread_local_value.hpp>

#include <Windows.h>
#include <abc/target_resolver.hpp>

#include <nlohmann/json-schema.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <limits>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace {

using Json = nlohmann::json;

constexpr std::size_t kMaximumStorageBytes = 4U * 1024U * 1024U;
constexpr std::size_t kMaximumConfigBytes = 1024U * 1024U;
// Config data is wrapped with schema metadata before it reaches durable storage.
// Keep the file limit large enough for a maximum-sized JSON document plus its
// compact envelope, while still bounding plugin-owned configuration I/O.
constexpr std::size_t kMaximumConfigEnvelopeBytes = kMaximumConfigBytes + 256U;
constexpr std::size_t kMaximumSchemaBytes = 256U * 1024U;
constexpr std::size_t kMaximumCallbackOutputBytes = 1024U * 1024U;

// The core is manually mapped and cannot carry loader-managed static TLS, so the
// per-thread status message for resolve_layout uses FLS storage instead of a static TLS variable.
// The SDK copies the message before the next call on the same thread.
ThreadLocalObject<std::string> g_layout_diagnostic;
ThreadLocalObject<std::string> g_hook_diagnostic;

abi::StatusV1 Status(const std::uint32_t code, const char* message = nullptr) noexcept {
    return {code, 0, {message, message == nullptr ? 0U : std::strlen(message)}};
}

abi::StatusV1 InvalidArgument(const char* message = "invalid argument") noexcept {
    return Status(abi::kSTATUS_V1_INVALID_ARGUMENT, message);
}

bool IsText(const std::string_view value) noexcept {
    return !value.empty() && value.find('\0') == std::string_view::npos;
}

bool IsSafeToken(const std::string_view value) noexcept {
    if (!IsText(value) || value.size() > 128 || value == "." || value == "..") return false;
    for (const char character : value) {
        const bool alpha_numeric = (character >= 'a' && character <= 'z') ||
            (character >= 'A' && character <= 'Z') ||
            (character >= '0' && character <= '9');
        if (!alpha_numeric && character != '.' && character != '_' && character != '-') return false;
    }
    return value.find("..") == std::string_view::npos;
}

bool IsSafeConfigSchemaId(const std::string_view value) noexcept {
    return IsSafeToken(value);
}

bool IsSafeRelativePath(const std::string_view value) noexcept {
    if (!IsText(value) || value.size() > 512 || value.front() == '/' || value.front() == '\\' ||
        value.find(':') != std::string_view::npos) {
        return false;
    }
    std::size_t begin{};
    while (begin < value.size()) {
        const std::size_t end = value.find_first_of("/\\", begin);
        const std::string_view component = value.substr(
            begin, end == std::string_view::npos ? value.size() - begin : end - begin);
        if (!IsSafeToken(component)) return false;
        if (end == std::string_view::npos) break;
        begin = end + 1;
    }
    return true;
}

std::wstring WideUtf8(const std::string_view value) {
    if (value.empty()) return {};
    const int required = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (required <= 0) return {};
    std::wstring result(static_cast<std::size_t>(required), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
            result.data(), required) != required) {
        return {};
    }
    return result;
}

std::span<const std::byte> AsBytes(const abi::ByteSpanV1 value) noexcept {
    return std::as_bytes(std::span(value.data, value.size));
}

abi::StatusV1 CopyBytes(
    const std::span<const std::uint8_t> source,
    const abi::MutableByteSpanV1 destination,
    std::size_t* inout_size) noexcept {
    if (inout_size == nullptr) return InvalidArgument("result size is required");
    const std::size_t required = source.size();
    if (destination.data == nullptr) {
        *inout_size = required;
        return Status(abi::kSTATUS_V1_OK);
    }
    if (*inout_size < required || destination.size < required) {
        *inout_size = required;
        return Status(abi::kSTATUS_V1_BUFFER_TOO_SMALL, "destination is too small");
    }
    if (required != 0) std::memcpy(destination.data, source.data(), required);
    *inout_size = required;
    return Status(abi::kSTATUS_V1_OK);
}

abi::StatusV1 CopyString(
    const std::string_view source, char* destination, std::size_t* inout_size) noexcept {
    if (inout_size == nullptr) return InvalidArgument("result size is required");
    const std::size_t required = source.size() + 1U;
    if (destination == nullptr) {
        *inout_size = required;
        return Status(abi::kSTATUS_V1_OK);
    }
    if (*inout_size < required) {
        *inout_size = required;
        return Status(abi::kSTATUS_V1_BUFFER_TOO_SMALL, "destination is too small");
    }
    std::memcpy(destination, source.data(), source.size());
    destination[source.size()] = '\0';
    *inout_size = required;
    return Status(abi::kSTATUS_V1_OK);
}

abi::StatusV1 StorageStatus(const StorageResult& result) noexcept {
    if (result.ok()) return Status(abi::kSTATUS_V1_OK);
    if (result.win32_error == ERROR_FILE_NOT_FOUND || result.win32_error == ERROR_PATH_NOT_FOUND) {
        return Status(abi::kSTATUS_V1_NOT_FOUND, "storage entry was not found");
    }
    if (result.error == StorageError::InvalidPath ||
        result.error == StorageError::PathOutsideRoot ||
        result.error == StorageError::ReparsePoint) {
        return InvalidArgument("storage path is outside the service root");
    }
    if (result.error == StorageError::SizeLimitExceeded) {
        return Status(abi::kSTATUS_V1_FAILED, "storage entry exceeds the service limit");
    }
    return Status(abi::kSTATUS_V1_FAILED, "storage operation failed");
}

bool SameOwner(
    const ScopedPluginServiceOwner& left,
    const ScopedPluginServiceOwner& right) noexcept {
    return left.scope != nullptr && right.scope != nullptr &&
        left.scope->Owner() == right.scope->Owner() &&
        left.scope->Generation() == right.scope->Generation();
}

std::string OwnerKey(const ScopedPluginServiceOwner& owner) {
    return owner.scope->Owner() + '#' + std::to_string(owner.scope->Generation());
}

bool IsExecutableAddress(const std::uintptr_t address) noexcept {
    MEMORY_BASIC_INFORMATION information{};
    if (address == 0 || VirtualQuery(reinterpret_cast<const void*>(address), &information,
                        sizeof(information)) != sizeof(information) ||
        information.State != MEM_COMMIT || (information.Protect & PAGE_GUARD) != 0) {
        return false;
    }
    const DWORD protection = information.Protect & 0xffU;
    return protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
        protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
}

bool IsPatchableRange(const std::uintptr_t address, const std::size_t size) noexcept {
    if (address == 0 || size == 0 || size > kMaximumConfigBytes ||
        address > (std::numeric_limits<std::uintptr_t>::max)() - size) {
        return false;
    }
    std::uintptr_t current = address;
    const std::uintptr_t end = address + size;
    while (current < end) {
        MEMORY_BASIC_INFORMATION information{};
        if (VirtualQuery(reinterpret_cast<const void*>(current), &information,
                sizeof(information)) != sizeof(information) ||
            information.State != MEM_COMMIT || (information.Protect & PAGE_GUARD) != 0 ||
            (information.Protect & 0xffU) == PAGE_NOACCESS) {
            return false;
        }
        const std::uintptr_t region_end = reinterpret_cast<std::uintptr_t>(information.BaseAddress) +
            information.RegionSize;
        if (region_end <= current) return false;
        current = (std::min)(region_end, end);
    }
    return true;
}

bool RangesOverlap(
    const std::uintptr_t left_address, const std::size_t left_size,
    const std::uintptr_t right_address, const std::size_t right_size) noexcept {
    const std::uintptr_t left_end = left_address + left_size;
    const std::uintptr_t right_end = right_address + right_size;
    return left_address < right_end && right_address < left_end;
}

std::chrono::milliseconds RemainingUntil(
    const std::chrono::steady_clock::time_point deadline) noexcept {
    if (deadline == std::chrono::steady_clock::time_point::max()) {
        return std::chrono::milliseconds::max();
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return std::chrono::milliseconds::zero();
    return std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
}

std::chrono::steady_clock::time_point DefaultHookRemovalDeadline() noexcept {
    return std::chrono::steady_clock::now() + std::chrono::seconds(1);
}

}  // namespace

class ScopedPlatformServices::Impl final {
public:
    struct ResourceState {
        ScopedPluginServiceOwner owner;
        std::uint64_t token{};
        std::atomic_bool active{true};
    };

    struct ConfigState final : ResourceState {
        std::string id;
        std::uint32_t version{};
        std::string schema_document;
        std::unique_ptr<nlohmann::json_schema::json_validator> validator;
    };

    struct SelfTestState final : ResourceState {
        std::string id;
        abi::DiagnosticSelfTestV1 callback{};
        void* callback_user{};
    };

    struct TaskState final : ResourceState {
        abi::TaskCallbackV1 callback{};
        void* callback_user{};
    };

    struct GameStopCleanupState final : ResourceState {
        abi::GameStopCleanupV1 callback{};
        void* callback_user{};
    };

    struct CommandState final : ResourceState {
        std::string name;
        std::string description;
        abi::CommandCallbackV1 callback{};
        void* callback_user{};
    };

    struct NotificationState final : ResourceState {
        abi::NotificationSeverityV1 severity{};
        std::string title;
        std::string body;
        std::uint32_t timeout_milliseconds{};
    };

    struct HookState final : ResourceState {
        std::uintptr_t target{};
        std::uint64_t node_id{};
        std::mutex removal_mutex;
        bool installed{};
    };

    struct PatchState final : ResourceState {
        std::uintptr_t address{};
        std::vector<std::uint8_t> original;
        bool applied{};
    };

    struct CallbackStats final {
        std::uint64_t calls{};
        std::uint64_t faults{};
        std::uint64_t slow_calls{};
    };

    struct WorkItem final {
        std::chrono::steady_clock::time_point due;
        std::uint64_t sequence{};
        std::shared_ptr<TaskState> task;
    };

    Impl(CoreMemoryServices memory_services, std::shared_ptr<ResourceLedger> ledger,
         std::shared_ptr<HookManager> hooks)
        : memory_services_(NormalizeCoreMemoryServices(std::move(memory_services))),
          ledger_(std::move(ledger)),
          hooks_(hooks ? std::move(hooks) : std::make_shared<HookManager>(CreateMinHookBackend(), ledger_)),
          started_(std::chrono::steady_clock::now()),
          worker_([this](std::stop_token stop_token) { RunWorker(stop_token); }) {}

    ~Impl() {
        worker_.request_stop();
        work_condition_.notify_all();
        if (worker_.joinable()) worker_.join();
        RevokeAllResources();
    }

    void Enqueue(std::chrono::milliseconds delay, const std::shared_ptr<TaskState>& task) {
        std::scoped_lock lock(work_mutex_);
        work_.push_back({std::chrono::steady_clock::now() + delay, ++next_work_sequence_, task});
        work_condition_.notify_all();
    }

    void CancelQueuedWork(const std::shared_ptr<TaskState>& task) noexcept {
        std::scoped_lock lock(work_mutex_);
        std::erase_if(work_, [&](const WorkItem& item) { return item.task == task; });
        work_condition_.notify_all();
    }

    void RecordCallback(const ScopedPluginServiceOwner& owner, bool fault,
                        std::chrono::steady_clock::duration elapsed) noexcept try {
        std::scoped_lock lock(stats_mutex_);
        CallbackStats& stats = callback_stats_[OwnerKey(owner)];
        ++stats.calls;
        if (fault) ++stats.faults;
        if (elapsed >= std::chrono::milliseconds(2)) ++stats.slow_calls;
    } catch (...) {
        // A missed sample must not discard a command result or skip task cleanup.
    }

    CallbackStats StatsFor(const ScopedPluginServiceOwner& owner) const {
        std::scoped_lock lock(stats_mutex_);
        const auto found = callback_stats_.find(OwnerKey(owner));
        return found == callback_stats_.end() ? CallbackStats{} : found->second;
    }

    [[nodiscard]] ScopedPlatformDiagnosticsView Snapshot(
        const ScopedPluginServiceOwner& owner) const noexcept {
        ScopedPlatformDiagnosticsView result;
        if (owner.scope == nullptr) return result;
        try {
            result.ledger_resources = owner.scope->Resources().size();
            const auto count = [&](const auto& states) {
                return static_cast<std::size_t>(std::count_if(
                    states.begin(), states.end(), [&](const auto& entry) {
                        return entry.second &&
                            entry.second->active.load(std::memory_order_acquire) &&
                            SameOwner(entry.second->owner, owner);
                    }));
            };
            {
                std::scoped_lock lock(mutex_);
                result.resources = {
                    count(configs_), count(self_tests_), count(tasks_),
                    count(commands_), count(notifications_), count(hooks_by_id_), count(patches_)};
            }
            {
                std::scoped_lock lock(work_mutex_);
                result.queued_tasks = static_cast<std::size_t>(std::count_if(
                    work_.begin(), work_.end(), [&](const WorkItem& item) {
                        return SameOwner(item.task->owner, owner);
                    }));
            }
            const CallbackStats statistics = StatsFor(owner);
            result.callback_calls = statistics.calls;
            result.callback_faults = statistics.faults;
            result.slow_callbacks = statistics.slow_calls;
        } catch (...) {
        }
        return result;
    }

    std::shared_ptr<SignatureUpdater> SignatureKnowledge(const std::filesystem::path& state) {
        const auto directory = state / L"signature-knowledge";
        std::scoped_lock lock(signature_mutex_);
        auto& cached = signature_updaters_[directory.wstring()];
        if (!cached) cached = std::make_shared<SignatureUpdater>(directory);
        return cached;
    }

    bool IsWorkerThread() const noexcept { return worker_.get_id() == std::this_thread::get_id(); }

    CoreMemoryServices memory_services_;
    std::mutex signature_mutex_;
    std::unordered_map<std::wstring, std::shared_ptr<SignatureUpdater>> signature_updaters_;
    std::shared_ptr<ResourceLedger> ledger_;
    std::shared_ptr<HookManager> hooks_;
    std::chrono::steady_clock::time_point started_;

    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, std::shared_ptr<ConfigState>> configs_;
    std::unordered_map<std::uint64_t, std::shared_ptr<SelfTestState>> self_tests_;
    std::unordered_map<std::uint64_t, std::shared_ptr<TaskState>> tasks_;
#if ABC_SDK_HAS_UE5
    CameraControlRegistry cameras_;
#endif
    std::unordered_map<std::uint64_t, std::shared_ptr<GameStopCleanupState>> game_stop_cleanups_;
    std::unordered_map<std::uint64_t, std::shared_ptr<CommandState>> commands_;
    std::unordered_map<std::uint64_t, std::shared_ptr<NotificationState>> notifications_;
    std::unordered_map<std::uint64_t, std::shared_ptr<HookState>> hooks_by_id_;
    std::unordered_map<std::uint64_t, std::shared_ptr<PatchState>> patches_;

    mutable std::mutex stats_mutex_;
    std::unordered_map<std::string, CallbackStats> callback_stats_;

private:
    void RunWorker(const std::stop_token stop_token) {
        std::unique_lock lock(work_mutex_);
        while (!stop_token.stop_requested()) {
            if (work_.empty()) {
                work_condition_.wait(lock, [&] {
                    return stop_token.stop_requested() || !work_.empty();
                });
                continue;
            }
            const auto next = std::min_element(
                work_.begin(), work_.end(), [](const WorkItem& left, const WorkItem& right) {
                    return left.due == right.due ? left.sequence < right.sequence : left.due < right.due;
                });
            const auto now = std::chrono::steady_clock::now();
            if (next->due > now) {
                // New work can have an earlier deadline than the item selected above.
                // Re-evaluate the queue after every notification instead of sleeping until
                // the stale deadline.
                const auto due = next->due;
                work_condition_.wait_until(lock, due);
                continue;
            }
            auto state = std::move(next->task);
            work_.erase(next);
            lock.unlock();
            if (state->active.exchange(false, std::memory_order_acq_rel)) {
                const abi::GenerationHandleV1 task{state->token, state->owner.scope->Generation()};
                const auto started = std::chrono::steady_clock::now();
                bool fault{};
                auto lease = state->owner.scope->AcquireCallback(task.generation);
                if (lease) {
                    try { state->callback(state->callback_user, task); } catch (...) { fault = true; }
                }
                RecordCallback(state->owner, fault, std::chrono::steady_clock::now() - started);
                static_cast<void>(state->owner.scope->Release(task.id));
            }
            state.reset();
            lock.lock();
        }
        work_.clear();
    }

    void RevokeAllResources() noexcept {
        // The worker is joined. Detach one record at a time without allocating a
        // shutdown snapshot. Release re-enters the service through its revoker.
        const auto drain = [this](auto& entries) {
            for (;;) {
                std::unique_lock lock(mutex_);
                if (entries.empty()) break;
                auto entry = entries.extract(entries.begin());
                lock.unlock();
                const auto& state = entry.mapped();
                if (state && state->owner.scope) {
                    static_cast<void>(state->owner.scope->Release(state->token));
                }
            }
        };
        drain(configs_);
        drain(self_tests_);
        drain(tasks_);
        drain(game_stop_cleanups_);
        drain(commands_);
        drain(notifications_);
        drain(hooks_by_id_);
        drain(patches_);
    }

    mutable std::mutex work_mutex_;
    std::condition_variable work_condition_;
    std::vector<WorkItem> work_;
    std::uint64_t next_work_sequence_{};
    std::jthread worker_;
};

namespace {

template <typename State>
bool Owns(const std::shared_ptr<State>& state, const ScopedPluginServiceOwner& owner,
          const abi::GenerationHandleV1 handle) noexcept {
    return state && state->active.load(std::memory_order_acquire) &&
        handle.id == state->token && owner.scope != nullptr &&
        state->owner.scope != nullptr && SameOwner(state->owner, owner) &&
        handle.generation == owner.scope->Generation();
}

template <typename State>
void RemoveState(
    std::unordered_map<std::uint64_t, std::shared_ptr<State>>& states,
    const std::shared_ptr<State>& state) noexcept {
    if (!state) return;
    state->active.store(false, std::memory_order_release);
    states.erase(state->token);
}

std::wstring StoragePath(const std::string_view relative_path) {
    std::wstring result = WideUtf8(relative_path);
    std::replace(result.begin(), result.end(), L'/', L'\\');
    return result;
}

std::wstring ConfigPath(const std::string_view id) {
    return L"config-" + WideUtf8(id) + L".json";
}

abi::StatusV1 EnsureStateDirectory(const ScopedPluginServiceOwner& owner) noexcept {
    if (owner.state_directory.empty()) return InvalidArgument("plugin state root is unavailable");
    try {
        std::error_code error;
        std::filesystem::create_directories(owner.state_directory, error);
        if (error || !std::filesystem::is_directory(owner.state_directory, error) || error) {
            return Status(abi::kSTATUS_V1_FAILED, "plugin state root is unavailable");
        }
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "plugin state root is unavailable");
    }
}

abi::StatusV1 EnsureConfigurationDirectory(const ScopedPluginServiceOwner& owner) noexcept {
    if (owner.configuration_directory.empty()) {
        return InvalidArgument("plugin configuration root is unavailable");
    }
    try {
        std::error_code error;
        std::filesystem::create_directories(owner.configuration_directory, error);
        if (error || !std::filesystem::is_directory(owner.configuration_directory, error) || error) {
            return Status(abi::kSTATUS_V1_FAILED, "plugin configuration root is unavailable");
        }
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "plugin configuration root is unavailable");
    }
}

std::shared_ptr<ScopedPlatformServices::Impl::ConfigState> FindConfig(
    ScopedPlatformServices::Impl& impl,
    const ScopedPluginServiceOwner& owner,
    const std::string_view id) {
    std::scoped_lock lock(impl.mutex_);
    const auto found = std::find_if(
        impl.configs_.begin(), impl.configs_.end(), [&](const auto& entry) {
            return entry.second && entry.second->active.load(std::memory_order_acquire) &&
                SameOwner(entry.second->owner, owner) && entry.second->id == id;
        });
    return found == impl.configs_.end() ? nullptr : found->second;
}

abi::StatusV1 ValidateConfigDocument(
    const ScopedPlatformServices::Impl::ConfigState& config,
    const abi::ByteSpanV1 document) noexcept {
    if (document.data == nullptr || document.size == 0 || document.size > kMaximumConfigBytes) {
        return InvalidArgument("configuration document is invalid");
    }
    try {
        if (!config.validator) return Status(abi::kSTATUS_V1_FAILED, "configuration schema is unavailable");
        const Json value = Json::parse(document.data, document.data + document.size);
        config.validator->validate(value);
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "configuration does not satisfy its schema");
    }
}

abi::StatusV1 ReadConfigEnvelope(
    const ScopedPluginServiceOwner& owner,
    const ScopedPlatformServices::Impl::ConfigState& config,
    std::uint32_t* version,
    std::vector<std::uint8_t>& document) noexcept {
    if (version == nullptr) return InvalidArgument();
    const abi::StatusV1 configuration_root = EnsureConfigurationDirectory(owner);
    if (configuration_root.code != abi::kSTATUS_V1_OK) return configuration_root;
    ReliableStorage storage(owner.configuration_directory.wstring());
    if (!storage.InitializationResult()) {
        return Status(abi::kSTATUS_V1_FAILED, "configuration storage unavailable");
    }
    const StorageReadResult read = storage.Read(ConfigPath(config.id), kMaximumConfigEnvelopeBytes);
    const abi::StatusV1 storage_status = StorageStatus(read.result);
    if (storage_status.code != abi::kSTATUS_V1_OK) return storage_status;
    try {
        const std::string envelope(
            reinterpret_cast<const char*>(read.bytes.data()), read.bytes.size());
        const Json parsed = Json::parse(envelope);
        if (!parsed.is_object() || !parsed.contains("schemaVersion") || !parsed.contains("data") ||
            !parsed["schemaVersion"].is_number_unsigned()) {
            return Status(abi::kSTATUS_V1_FAILED, "stored configuration envelope is invalid");
        }
        const std::uint64_t stored_version = parsed["schemaVersion"].get<std::uint64_t>();
        if (stored_version == 0 || stored_version > UINT32_MAX) {
            return Status(abi::kSTATUS_V1_FAILED, "stored configuration version is invalid");
        }
        const std::string data = parsed["data"].dump();
        if (data.size() > kMaximumConfigBytes) {
            return Status(abi::kSTATUS_V1_FAILED, "stored configuration is too large");
        }
        *version = static_cast<std::uint32_t>(stored_version);
        document.assign(data.begin(), data.end());
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "stored configuration is not valid JSON");
    }
}

void RemoveConfig(ScopedPlatformServices::Impl& impl,
                  const std::shared_ptr<ScopedPlatformServices::Impl::ConfigState>& state) noexcept {
    std::scoped_lock lock(impl.mutex_);
    RemoveState(impl.configs_, state);
}

void RemoveSelfTest(ScopedPlatformServices::Impl& impl,
                    const std::shared_ptr<ScopedPlatformServices::Impl::SelfTestState>& state) noexcept {
    std::scoped_lock lock(impl.mutex_);
    RemoveState(impl.self_tests_, state);
}

void RemoveTask(ScopedPlatformServices::Impl& impl,
                const std::shared_ptr<ScopedPlatformServices::Impl::TaskState>& state) noexcept {
    std::scoped_lock lock(impl.mutex_);
    impl.CancelQueuedWork(state);
    RemoveState(impl.tasks_, state);
}

void RemoveCommand(ScopedPlatformServices::Impl& impl,
                   const std::shared_ptr<ScopedPlatformServices::Impl::CommandState>& state) noexcept {
    std::scoped_lock lock(impl.mutex_);
    RemoveState(impl.commands_, state);
}

void RemoveNotification(
    ScopedPlatformServices::Impl& impl,
    const std::shared_ptr<ScopedPlatformServices::Impl::NotificationState>& state) noexcept {
    std::scoped_lock lock(impl.mutex_);
    RemoveState(impl.notifications_, state);
}

void RemovePatch(ScopedPlatformServices::Impl& impl,
                 const std::shared_ptr<ScopedPlatformServices::Impl::PatchState>& state) noexcept {
    if (!state) return;
    state->active.store(false, std::memory_order_release);
    if (state->applied && impl.memory_services_.memory) {
        static_cast<void>(impl.memory_services_.memory->PatchMemory(
            state->address, state->original.data(), state->original.size()));
        state->applied = false;
    }
    std::scoped_lock lock(impl.mutex_);
    impl.patches_.erase(state->token);
}

bool RemoveHook(
    ScopedPlatformServices::Impl& impl,
    const std::shared_ptr<ScopedPlatformServices::Impl::HookState>& state,
    const std::chrono::steady_clock::time_point deadline) noexcept {
    if (!state) return true;
    std::scoped_lock removal_lock(state->removal_mutex);
    if (!state->active.load(std::memory_order_acquire)) return true;
    if (state->installed) {
        if (!state->owner.scope || !impl.hooks_) return false;
        if (impl.hooks_->RemoveHook(state->node_id, RemainingUntil(deadline)) != HookRemoveResult::Removed) {
            return false;
        }
        state->installed = false;
    }
    state->active.store(false, std::memory_order_release);
    std::scoped_lock lock(impl.mutex_);
    impl.hooks_by_id_.erase(state->node_id);
    return true;
}

}  // namespace

ScopedPlatformServices::ScopedPlatformServices(
    CoreMemoryServices memory_services, std::shared_ptr<ResourceLedger> ledger)
    : ScopedPlatformServices(
          std::move(memory_services), std::move(ledger), CreateMinHookBackend()) {}

ScopedPlatformServices::ScopedPlatformServices(
    CoreMemoryServices memory_services, std::shared_ptr<ResourceLedger> ledger,
    std::unique_ptr<HookBackend> hook_backend)
    : impl_(std::make_unique<Impl>(
          std::move(memory_services), ledger, std::make_shared<HookManager>(std::move(hook_backend), ledger))) {}

ScopedPlatformServices::ScopedPlatformServices(
    CoreMemoryServices memory_services, std::shared_ptr<ResourceLedger> ledger, std::shared_ptr<HookManager> hooks)
    : impl_(std::make_unique<Impl>(std::move(memory_services), std::move(ledger), std::move(hooks))) {}

ScopedPlatformServices::~ScopedPlatformServices() = default;

std::shared_ptr<HookManager> ScopedPlatformServices::Hooks() const noexcept {
    return impl_->hooks_;
}

bool ScopedPlatformServices::IsWorkerThread() const noexcept {
    return impl_ && impl_->IsWorkerThread();
}

abi::StatusV1 ScopedPlatformServices::RegisterConfigSchema(
    const ScopedPluginServiceOwner& owner,
    const std::string_view schema_id,
    const std::uint32_t schema_version,
    const abi::ByteSpanV1 schema_json,
    abi::GenerationHandleV1* handle) noexcept {
    if (owner.scope == nullptr || handle == nullptr || !IsSafeConfigSchemaId(schema_id) ||
        schema_version == 0 || schema_json.data == nullptr || schema_json.size == 0 ||
        schema_json.size > kMaximumSchemaBytes) {
        return InvalidArgument("configuration schema is invalid");
    }
    std::shared_ptr<Impl::ConfigState> state;
    try {
        const std::string schema(
            reinterpret_cast<const char*>(schema_json.data), schema_json.size);
        const Json parsed = Json::parse(schema);
        if (!parsed.is_object()) return InvalidArgument("configuration schema must be an object");
        state = std::make_shared<Impl::ConfigState>();
        state->owner = owner;
        state->id = std::string(schema_id);
        state->version = schema_version;
        state->schema_document = schema;
        state->validator = std::make_unique<nlohmann::json_schema::json_validator>(parsed);
        bool inserted{};
        bool conflict{};
        abi::GenerationHandleV1 existing{};
        {
            std::scoped_lock lock(impl_->mutex_);
            const auto found = std::find_if(
                impl_->configs_.begin(), impl_->configs_.end(), [&](const auto& entry) {
                    return entry.second && entry.second->active.load(std::memory_order_acquire) &&
                        SameOwner(entry.second->owner, owner) && entry.second->id == schema_id;
                });
            if (found != impl_->configs_.end()) {
                // A generation that failed after registering keeps its schema, and the host
                // retries that same generation through on_load. Handing back the live handle
                // makes the retry idempotent instead of parking the plugin in a permanent
                // conflict; another document or version under the same id stays a conflict.
                if (found->second->version == schema_version &&
                    found->second->schema_document == schema) {
                    existing = {found->first, owner.scope->Generation()};
                } else {
                    conflict = true;
                }
            } else {
                state->token = owner.scope->Register(
                    PluginResourceKind::Config, "config.schema:" + state->id,
                    [this, state] { RemoveConfig(*impl_, state); });
                if (state->token == 0) {
                    return Status(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
                }
                inserted = impl_->configs_.emplace(state->token, state).second;
            }
        }
        if (conflict) {
            return Status(abi::kSTATUS_V1_CONFLICT, "configuration schema is already registered");
        }
        if (existing.id != 0) {
            *handle = existing;
            return Status(abi::kSTATUS_V1_OK);
        }
        if (!inserted) {
            static_cast<void>(owner.scope->Release(state->token));
            return Status(abi::kSTATUS_V1_FAILED, "configuration schema registration failed");
        }
        *handle = {state->token, owner.scope->Generation()};
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        if (state && state->token != 0) static_cast<void>(owner.scope->Release(state->token));
        return Status(abi::kSTATUS_V1_FAILED, "configuration schema is not valid");
    }
}

abi::StatusV1 ScopedPlatformServices::UnregisterConfigSchema(
    const ScopedPluginServiceOwner& owner, const abi::GenerationHandleV1 handle) noexcept {
    std::shared_ptr<Impl::ConfigState> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = impl_->configs_.find(handle.id);
        if (found != impl_->configs_.end()) state = found->second;
    }
    if (!Owns(state, owner, handle)) return Status(abi::kSTATUS_V1_NOT_FOUND, "configuration schema handle is stale");
    return owner.scope->Release(handle.id)
        ? Status(abi::kSTATUS_V1_OK)
        : Status(abi::kSTATUS_V1_NOT_FOUND, "configuration schema handle is stale");
}

abi::StatusV1 ScopedPlatformServices::ReadConfig(
    const ScopedPluginServiceOwner& owner,
    const std::string_view schema_id,
    std::uint32_t* schema_version,
    const abi::MutableByteSpanV1 destination,
    std::size_t* inout_size) noexcept {
    if (owner.scope == nullptr || !IsSafeConfigSchemaId(schema_id)) return InvalidArgument();
    const auto config = FindConfig(*impl_, owner, schema_id);
    if (!config) return Status(abi::kSTATUS_V1_NOT_FOUND, "configuration schema is not registered");
    std::vector<std::uint8_t> document;
    const abi::StatusV1 status = ReadConfigEnvelope(owner, *config, schema_version, document);
    if (status.code != abi::kSTATUS_V1_OK) return status;
    return CopyBytes(document, destination, inout_size);
}

abi::StatusV1 ScopedPlatformServices::WriteConfig(
    const ScopedPluginServiceOwner& owner,
    const std::string_view schema_id,
    const std::uint32_t schema_version,
    const abi::ByteSpanV1 document) noexcept {
    if (owner.scope == nullptr || !IsSafeConfigSchemaId(schema_id) ||
        owner.configuration_directory.empty()) {
        return InvalidArgument();
    }
    const auto config = FindConfig(*impl_, owner, schema_id);
    if (!config) return Status(abi::kSTATUS_V1_NOT_FOUND, "configuration schema is not registered");
    const abi::StatusV1 configuration_root = EnsureConfigurationDirectory(owner);
    if (configuration_root.code != abi::kSTATUS_V1_OK) return configuration_root;
    if (config->version != schema_version) {
        return Status(abi::kSTATUS_V1_CONFLICT, "configuration schema version is not registered");
    }
    const abi::StatusV1 validation = ValidateConfigDocument(*config, document);
    if (validation.code != abi::kSTATUS_V1_OK) return validation;
    try {
        const Json value = Json::parse(document.data, document.data + document.size);
        if (value.dump().size() > kMaximumConfigBytes) {
            return Status(abi::kSTATUS_V1_FAILED, "canonical configuration is too large");
        }
        Json envelope;
        envelope["schemaVersion"] = schema_version;
        envelope["data"] = value;
        const std::string serialized = envelope.dump();
        if (serialized.size() > kMaximumConfigEnvelopeBytes) {
            return Status(abi::kSTATUS_V1_FAILED, "configuration envelope is too large");
        }
        ReliableStorage storage(owner.configuration_directory.wstring());
        if (!storage.InitializationResult()) {
            return Status(abi::kSTATUS_V1_FAILED, "configuration storage unavailable");
        }
        const StorageResult written = storage.WriteAtomic(
            ConfigPath(config->id), std::as_bytes(std::span(serialized.data(), serialized.size())));
        return StorageStatus(written);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "configuration write failed");
    }
}

abi::StatusV1 ScopedPlatformServices::MigrateConfig(
    const ScopedPluginServiceOwner& owner,
    const std::string_view schema_id,
    const abi::ConfigMigrationV1 migration,
    void* migration_user) noexcept {
    if (owner.scope == nullptr || !IsSafeConfigSchemaId(schema_id) || migration == nullptr) {
        return InvalidArgument();
    }
    const auto config = FindConfig(*impl_, owner, schema_id);
    if (!config) return Status(abi::kSTATUS_V1_NOT_FOUND, "configuration schema is not registered");
    std::uint32_t stored_version{};
    std::vector<std::uint8_t> source;
    const abi::StatusV1 read = ReadConfigEnvelope(owner, *config, &stored_version, source);
    if (read.code != abi::kSTATUS_V1_OK) return read;
    if (stored_version == config->version) return Status(abi::kSTATUS_V1_OK);
    std::size_t required{};
    abi::StatusV1 result{};
    try {
        result = migration(migration_user, stored_version, {source.data(), source.size()}, {nullptr, 0}, &required);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "configuration migration raised an exception");
    }
    if ((result.code != abi::kSTATUS_V1_OK && result.code != abi::kSTATUS_V1_BUFFER_TOO_SMALL) ||
        required == 0 || required > kMaximumCallbackOutputBytes) {
        return Status(abi::kSTATUS_V1_FAILED, "configuration migration did not provide an output size");
    }
    std::vector<std::uint8_t> destination(required);
    try {
        result = migration(
            migration_user, stored_version, {source.data(), source.size()},
            {destination.data(), destination.size()}, &required);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "configuration migration raised an exception");
    }
    if (result.code != abi::kSTATUS_V1_OK || required > destination.size()) {
        return Status(abi::kSTATUS_V1_FAILED, "configuration migration failed");
    }
    destination.resize(required);
    return WriteConfig(owner, schema_id, config->version, {destination.data(), destination.size()});
}

abi::StatusV1 ScopedPlatformServices::ReadStorage(
    const ScopedPluginServiceOwner& owner,
    const std::string_view relative_path,
    const abi::MutableByteSpanV1 destination,
    std::size_t* inout_size) noexcept {
    if (owner.state_directory.empty() || !IsSafeRelativePath(relative_path)) return InvalidArgument();
    try {
        const abi::StatusV1 state_root = EnsureStateDirectory(owner);
        if (state_root.code != abi::kSTATUS_V1_OK) return state_root;
        ReliableStorage storage(owner.state_directory.wstring());
        if (!storage.InitializationResult()) return Status(abi::kSTATUS_V1_FAILED, "state storage unavailable");
        const StorageReadResult read = storage.Read(StoragePath(relative_path), kMaximumStorageBytes);
        const abi::StatusV1 status = StorageStatus(read.result);
        if (status.code != abi::kSTATUS_V1_OK) return status;
        return CopyBytes(
            std::span(reinterpret_cast<const std::uint8_t*>(read.bytes.data()), read.bytes.size()),
            destination, inout_size);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "storage read failed");
    }
}

abi::StatusV1 ScopedPlatformServices::WriteStorage(
    const ScopedPluginServiceOwner& owner,
    const std::string_view relative_path,
    const abi::ByteSpanV1 source) noexcept {
    if (owner.state_directory.empty() || !IsSafeRelativePath(relative_path) ||
        (source.data == nullptr && source.size != 0) || source.size > kMaximumStorageBytes) {
        return InvalidArgument();
    }
    try {
        const abi::StatusV1 state_root = EnsureStateDirectory(owner);
        if (state_root.code != abi::kSTATUS_V1_OK) return state_root;
        ReliableStorage storage(owner.state_directory.wstring());
        if (!storage.InitializationResult()) return Status(abi::kSTATUS_V1_FAILED, "state storage unavailable");
        return StorageStatus(storage.WriteAtomic(StoragePath(relative_path), AsBytes(source)));
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "storage write failed");
    }
}

abi::StatusV1 ScopedPlatformServices::RemoveStorage(
    const ScopedPluginServiceOwner& owner, const std::string_view relative_path) noexcept {
    if (owner.state_directory.empty() || !IsSafeRelativePath(relative_path)) return InvalidArgument();
    try {
        const abi::StatusV1 state_root = EnsureStateDirectory(owner);
        if (state_root.code != abi::kSTATUS_V1_OK) return state_root;
        ReliableStorage storage(owner.state_directory.wstring());
        if (!storage.InitializationResult()) return Status(abi::kSTATUS_V1_FAILED, "state storage unavailable");
        return StorageStatus(storage.Delete(StoragePath(relative_path)));
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "storage delete failed");
    }
}

abi::StatusV1 ScopedPlatformServices::RuntimeInfo(
    const ScopedPluginServiceOwner& owner, abi::RuntimeInfoV1* snapshot) noexcept {
    if (owner.scope == nullptr || snapshot == nullptr || snapshot->struct_size < sizeof(*snapshot)) {
        return InvalidArgument();
    }
    snapshot->runtime_version_major = abi::kSDK_VERSION_MAJOR;
    snapshot->runtime_version_minor = abi::kSDK_VERSION_MINOR;
    snapshot->runtime_version_patch = abi::kSDK_VERSION_PATCH;
    snapshot->process_id = GetCurrentProcessId();
    snapshot->thread_id = GetCurrentThreadId();
    snapshot->uptime_milliseconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - impl_->started_).count());
    snapshot->plugin_generation = owner.scope->Generation();
    return Status(abi::kSTATUS_V1_OK);
}

abi::StatusV1 ScopedPlatformServices::RuntimeVersion(
    char* destination, std::size_t* inout_size) noexcept {
    return CopyString(abi::kSDK_VERSION_STRING, destination, inout_size);
}

abi::StatusV1 ScopedPlatformServices::RegisterSelfTest(
    const ScopedPluginServiceOwner& owner,
    const std::string_view id,
    const abi::DiagnosticSelfTestV1 callback,
    void* callback_user,
    abi::GenerationHandleV1* handle) noexcept {
    if (owner.scope == nullptr || handle == nullptr || callback == nullptr || !IsSafeToken(id)) {
        return InvalidArgument();
    }
    std::shared_ptr<Impl::SelfTestState> state;
    try {
        state = std::make_shared<Impl::SelfTestState>();
        state->owner = owner;
        state->id = std::string(id);
        state->callback = callback;
        state->callback_user = callback_user;
        bool duplicate{};
        {
            std::scoped_lock lock(impl_->mutex_);
            state->token = owner.scope->Register(
                PluginResourceKind::Diagnostics, "diagnostics.self-test:" + state->id,
                [this, state] { RemoveSelfTest(*impl_, state); });
            if (state->token == 0) return Status(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
            duplicate = std::any_of(
                impl_->self_tests_.begin(), impl_->self_tests_.end(), [&](const auto& entry) {
                    return entry.second && entry.second->active.load(std::memory_order_acquire) &&
                        SameOwner(entry.second->owner, owner) && entry.second->id == id;
                });
            if (!duplicate) impl_->self_tests_.emplace(state->token, state);
        }
        if (duplicate) {
            static_cast<void>(owner.scope->Release(state->token));
            return Status(abi::kSTATUS_V1_CONFLICT, "self-test id is already registered");
        }
        *handle = {state->token, owner.scope->Generation()};
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        if (state && state->token) static_cast<void>(owner.scope->Release(state->token));
        return Status(abi::kSTATUS_V1_FAILED, "self-test registration failed");
    }
}

abi::StatusV1 ScopedPlatformServices::UnregisterSelfTest(
    const ScopedPluginServiceOwner& owner, const abi::GenerationHandleV1 handle) noexcept {
    std::shared_ptr<Impl::SelfTestState> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = impl_->self_tests_.find(handle.id);
        if (found != impl_->self_tests_.end()) state = found->second;
    }
    if (!Owns(state, owner, handle)) return Status(abi::kSTATUS_V1_NOT_FOUND, "self-test handle is stale");
    return owner.scope->Release(handle.id)
        ? Status(abi::kSTATUS_V1_OK)
        : Status(abi::kSTATUS_V1_NOT_FOUND, "self-test handle is stale");
}

abi::StatusV1 ScopedPlatformServices::RunSelfTest(
    const ScopedPluginServiceOwner& owner,
    const std::string_view id,
    const abi::MutableByteSpanV1 destination,
    std::size_t* inout_size) noexcept {
    if (owner.scope == nullptr || !IsSafeToken(id) || inout_size == nullptr) return InvalidArgument();
    std::shared_ptr<Impl::SelfTestState> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = std::find_if(
            impl_->self_tests_.begin(), impl_->self_tests_.end(), [&](const auto& entry) {
                return entry.second && entry.second->active.load(std::memory_order_acquire) &&
                    entry.second->id == id && SameOwner(entry.second->owner, owner);
            });
        if (found != impl_->self_tests_.end()) state = found->second;
    }
    if (!state) return Status(abi::kSTATUS_V1_NOT_FOUND, "self-test is not registered");
    auto lease = state->owner.scope->AcquireCallback(state->owner.scope->Generation());
    if (!lease) return Status(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    try {
        return state->callback(state->callback_user, destination, inout_size);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "self-test raised an exception");
    }
}

abi::StatusV1 ScopedPlatformServices::DiagnosticsSnapshot(
    const ScopedPluginServiceOwner& owner,
    const abi::MutableByteSpanV1 destination,
    std::size_t* inout_size) noexcept {
    if (owner.scope == nullptr) return InvalidArgument();
    try {
        const ScopedPlatformDiagnosticsView diagnostics = Snapshot(owner);
        Json snapshot;
        snapshot["schemaVersion"] = 1;
        snapshot["plugin"] = {
            {"id", owner.scope->Owner()}, {"generation", owner.scope->Generation()}};
        snapshot["ledgerResources"] = diagnostics.ledger_resources;
        snapshot["resources"] = {
            {"schemas", diagnostics.resources.configs},
            {"selfTests", diagnostics.resources.self_tests},
            {"tasks", diagnostics.resources.tasks},
            {"commands", diagnostics.resources.commands},
            {"notifications", diagnostics.resources.notifications},
            {"hooks", diagnostics.resources.hooks},
            {"patches", diagnostics.resources.patches}};
        snapshot["queuedTasks"] = diagnostics.queued_tasks;
        snapshot["callbacks"] = {
            {"calls", diagnostics.callback_calls},
            {"faults", diagnostics.callback_faults},
            {"slowCalls", diagnostics.slow_callbacks}};
        const std::string encoded = snapshot.dump();
        return CopyBytes(
            std::span(reinterpret_cast<const std::uint8_t*>(encoded.data()), encoded.size()),
            destination, inout_size);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "diagnostics snapshot failed");
    }
}

ScopedPlatformDiagnosticsView ScopedPlatformServices::Snapshot(
    const ScopedPluginServiceOwner& owner) const noexcept {
    return impl_ == nullptr ? ScopedPlatformDiagnosticsView{} : impl_->Snapshot(owner);
}

abi::StatusV1 ScopedPlatformServices::Schedule(
    const ScopedPluginServiceOwner& owner,
    const std::uint32_t delay_milliseconds,
    const abi::TaskCallbackV1 callback,
    void* callback_user,
    abi::GenerationHandleV1* handle) noexcept {
    if (owner.scope == nullptr || callback == nullptr || handle == nullptr) return InvalidArgument();
    std::shared_ptr<Impl::TaskState> state;
    try {
        state = std::make_shared<Impl::TaskState>();
        state->owner = owner;
        state->callback = callback;
        state->callback_user = callback_user;
        {
            std::scoped_lock lock(impl_->mutex_);
            state->token = owner.scope->Register(
                PluginResourceKind::Task, "scheduler.task",
                [this, state] { RemoveTask(*impl_, state); });
            if (!state->token) return Status(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
            impl_->tasks_.emplace(state->token, state);
            impl_->Enqueue(std::chrono::milliseconds(delay_milliseconds), state);
        }
        *handle = {state->token, owner.scope->Generation()};
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        if (state && state->token) static_cast<void>(owner.scope->Release(state->token));
        return Status(abi::kSTATUS_V1_FAILED, "task scheduling failed");
    }
}

abi::StatusV1 ScopedPlatformServices::CancelTask(
    const ScopedPluginServiceOwner& owner, const abi::GenerationHandleV1 handle) noexcept {
    std::shared_ptr<Impl::TaskState> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = impl_->tasks_.find(handle.id);
        if (found != impl_->tasks_.end()) state = found->second;
    }
    if (!Owns(state, owner, handle)) return Status(abi::kSTATUS_V1_NOT_FOUND, "task handle is stale");
    return owner.scope->Release(handle.id)
        ? Status(abi::kSTATUS_V1_CANCELLED)
        : Status(abi::kSTATUS_V1_NOT_FOUND, "task handle is stale");
}

#if ABC_SDK_HAS_UE5
abi::StatusV1 ScopedPlatformServices::RequestCameraControl(PluginScope& scope, std::uint32_t priority) {
    return Status(impl_->cameras_.Request(scope, priority));
}
#endif

abi::StatusV1 ScopedPlatformServices::RegisterGameStopCleanup(
    const ScopedPluginServiceOwner& owner, abi::GameStopCleanupV1 callback,
    void* callback_user, abi::GenerationHandleV1* handle) noexcept {
    if (!owner.scope || !callback || !handle) return InvalidArgument();
    std::shared_ptr<Impl::GameStopCleanupState> state;
    try {
        state = std::make_shared<Impl::GameStopCleanupState>();
        state->owner = owner;
        state->callback = callback;
        state->callback_user = callback_user;
        {
            std::scoped_lock lock(impl_->mutex_);
            state->token = owner.scope->Register(PluginResourceKind::GameStopCleanup,
                "game.stop-cleanup", [this, state] {
                    std::scoped_lock lock(impl_->mutex_);
                    RemoveState(impl_->game_stop_cleanups_, state);
                });
            if (!state->token) return Status(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
            impl_->game_stop_cleanups_.emplace(state->token, state);
        }
        *handle = {state->token, owner.scope->Generation()};
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        if (state && state->token) static_cast<void>(owner.scope->Release(state->token));
        return Status(abi::kSTATUS_V1_FAILED, "game cleanup registration failed");
    }
}

abi::StatusV1 ScopedPlatformServices::UnregisterGameStopCleanup(
    const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept {
    std::shared_ptr<Impl::GameStopCleanupState> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = impl_->game_stop_cleanups_.find(handle.id);
        if (found != impl_->game_stop_cleanups_.end()) state = found->second;
    }
    if (!Owns(state, owner, handle)) return Status(abi::kSTATUS_V1_NOT_FOUND, "game cleanup handle is stale");
    return owner.scope->Release(handle.id)
        ? Status(abi::kSTATUS_V1_OK) : Status(abi::kSTATUS_V1_NOT_FOUND);
}

std::vector<ScopedGameStopCleanup> ScopedPlatformServices::GameStopCleanups(
    const ScopedPluginServiceOwner& owner) const {
    std::vector<std::pair<std::uint64_t, ScopedGameStopCleanup>> ordered;
    {
        std::scoped_lock lock(impl_->mutex_);
        for (const auto& [token, state] : impl_->game_stop_cleanups_) {
            if (state->active.load(std::memory_order_acquire) && SameOwner(state->owner, owner))
                ordered.emplace_back(token, ScopedGameStopCleanup{
                    state->owner.scope, state->callback, state->callback_user});
        }
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<ScopedGameStopCleanup> result;
    result.reserve(ordered.size());
    for (auto& entry : ordered) result.push_back(std::move(entry.second));
    return result;
}

abi::StatusV1 ScopedPlatformServices::RegisterCommand(
    const ScopedPluginServiceOwner& owner,
    const std::string_view name,
    const std::string_view description,
    const abi::CommandCallbackV1 callback,
    void* callback_user,
    abi::GenerationHandleV1* handle) noexcept {
    if (owner.scope == nullptr || handle == nullptr || callback == nullptr || !IsSafeToken(name) ||
        description.size() > 512 || description.find('\0') != std::string_view::npos) {
        return InvalidArgument();
    }
    std::shared_ptr<Impl::CommandState> state;
    try {
        state = std::make_shared<Impl::CommandState>();
        state->owner = owner;
        state->name = std::string(name);
        state->description = std::string(description);
        state->callback = callback;
        state->callback_user = callback_user;
        bool duplicate{};
        {
            std::scoped_lock lock(impl_->mutex_);
            state->token = owner.scope->Register(
                PluginResourceKind::Command, "command:" + state->name,
                [this, state] { RemoveCommand(*impl_, state); });
            if (state->token == 0) return Status(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
            duplicate = std::any_of(
                impl_->commands_.begin(), impl_->commands_.end(), [&](const auto& entry) {
                    return entry.second && entry.second->active.load(std::memory_order_acquire) &&
                        entry.second->name == name;
                });
            if (!duplicate) impl_->commands_.emplace(state->token, state);
        }
        if (duplicate) {
            static_cast<void>(owner.scope->Release(state->token));
            return Status(abi::kSTATUS_V1_CONFLICT, "command name is already registered");
        }
        *handle = {state->token, owner.scope->Generation()};
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        if (state && state->token) static_cast<void>(owner.scope->Release(state->token));
        return Status(abi::kSTATUS_V1_FAILED, "command registration failed");
    }
}

abi::StatusV1 ScopedPlatformServices::UnregisterCommand(
    const ScopedPluginServiceOwner& owner, const abi::GenerationHandleV1 handle) noexcept {
    std::shared_ptr<Impl::CommandState> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = impl_->commands_.find(handle.id);
        if (found != impl_->commands_.end()) state = found->second;
    }
    if (!Owns(state, owner, handle)) return Status(abi::kSTATUS_V1_NOT_FOUND, "command handle is stale");
    return owner.scope->Release(handle.id)
        ? Status(abi::kSTATUS_V1_OK)
        : Status(abi::kSTATUS_V1_NOT_FOUND, "command handle is stale");
}

abi::StatusV1 ScopedPlatformServices::InvokeCommand(
    const ScopedPluginServiceOwner& owner,
    const std::string_view name,
    const std::string_view arguments,
    const abi::MutableByteSpanV1 destination,
    std::size_t* inout_size) noexcept {
    if (owner.scope == nullptr || !IsSafeToken(name) || arguments.find('\0') != std::string_view::npos ||
        inout_size == nullptr) {
        return InvalidArgument();
    }
    std::shared_ptr<Impl::CommandState> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = std::find_if(
            impl_->commands_.begin(), impl_->commands_.end(), [&](const auto& entry) {
                return entry.second && entry.second->active.load(std::memory_order_acquire) &&
                    entry.second->name == name;
            });
        if (found != impl_->commands_.end()) state = found->second;
    }
    if (!state) return Status(abi::kSTATUS_V1_NOT_FOUND, "command is not registered");
    auto lease = state->owner.scope->AcquireCallback(state->owner.scope->Generation());
    if (!lease) return Status(abi::kSTATUS_V1_UNAVAILABLE, "command owner is stopping");
    const auto started = std::chrono::steady_clock::now();
    bool fault{};
    abi::StatusV1 result{};
    try {
        result = state->callback(state->callback_user, {arguments.data(), arguments.size()}, destination, inout_size);
    } catch (...) {
        fault = true;
        result = Status(abi::kSTATUS_V1_FAILED, "command callback raised an exception");
    }
    impl_->RecordCallback(state->owner, fault, std::chrono::steady_clock::now() - started);
    return result;
}

abi::StatusV1 ScopedPlatformServices::PostNotification(
    const ScopedPluginServiceOwner& owner,
    const abi::NotificationSeverityV1 severity,
    const std::string_view title,
    const std::string_view body,
    const std::uint32_t timeout_milliseconds,
    abi::GenerationHandleV1* handle) noexcept {
    if (owner.scope == nullptr || handle == nullptr || !IsText(title) || body.find('\0') != std::string_view::npos ||
        title.size() > 256 || body.size() > 4096 || severity > abi::kNOTIFICATION_V1_ERROR) {
        return InvalidArgument();
    }
    std::shared_ptr<Impl::NotificationState> state;
    try {
        state = std::make_shared<Impl::NotificationState>();
        state->owner = owner;
        state->severity = severity;
        state->title = std::string(title);
        state->body = std::string(body);
        state->timeout_milliseconds = timeout_milliseconds;
        {
            std::scoped_lock lock(impl_->mutex_);
            state->token = owner.scope->Register(
                PluginResourceKind::Notification, "notification:" + state->title,
                [this, state] { RemoveNotification(*impl_, state); });
            if (state->token == 0) return Status(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
            impl_->notifications_.emplace(state->token, state);
        }
        *handle = {state->token, owner.scope->Generation()};
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        if (state && state->token) static_cast<void>(owner.scope->Release(state->token));
        return Status(abi::kSTATUS_V1_FAILED, "notification post failed");
    }
}

abi::StatusV1 ScopedPlatformServices::DismissNotification(
    const ScopedPluginServiceOwner& owner, const abi::GenerationHandleV1 handle) noexcept {
    std::shared_ptr<Impl::NotificationState> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = impl_->notifications_.find(handle.id);
        if (found != impl_->notifications_.end()) state = found->second;
    }
    if (!Owns(state, owner, handle)) return Status(abi::kSTATUS_V1_NOT_FOUND, "notification handle is stale");
    return owner.scope->Release(handle.id)
        ? Status(abi::kSTATUS_V1_OK)
        : Status(abi::kSTATUS_V1_NOT_FOUND, "notification handle is stale");
}

namespace {
void MergeOriginalSectionMatches(ScopedPlatformServices::Impl& impl,
    const mem::SectionInfo& section, const mem::Pattern& pattern,
    std::vector<std::uintptr_t>& matches, std::size_t limit) {
    if (!limit) { matches.clear(); return; }
    std::vector<std::uint8_t> pristine(pattern.Size());
    std::size_t raw_limit = limit;
    for (;;) {
        const auto raw_count = matches.size();
        std::erase_if(matches, [&](const auto address) {
            return !impl.hooks_->ReadOriginalBytes(address, pristine.data(), pristine.size()) ||
                pattern.FindAll(pristine, 1).empty();
        });
        if (raw_count < raw_limit || matches.size() >= limit) break;
        raw_limit += raw_count - matches.size();
        matches = impl.memory_services_.patterns->ScanSection(section, pattern, raw_limit);
    }
    std::vector<std::uint8_t> bytes, masks;
    bytes.reserve(pattern.Size()); masks.reserve(pattern.Size());
    for (const auto byte : pattern.Bytes()) { bytes.push_back(byte.value); masks.push_back(byte.mask); }
    const auto restored = impl.hooks_->FindMatchingHookedAnchors(section.base, section.virtual_size, bytes, masks);
    matches.insert(matches.end(), restored.begin(), restored.end());
    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    if (matches.size() > limit) matches.resize(limit);
}
std::vector<std::uintptr_t> ScanOriginalSection(ScopedPlatformServices::Impl& impl,
    const mem::SectionInfo& section, const mem::Pattern& pattern, std::size_t limit) {
    auto matches = impl.memory_services_.patterns->ScanSection(section, pattern, limit);
    MergeOriginalSectionMatches(impl, section, pattern, matches, limit);
    return matches;
}
std::vector<std::vector<std::uintptr_t>> ScanOriginalSectionBatch(ScopedPlatformServices::Impl& impl,
    const mem::SectionInfo& section, std::span<const mem::Pattern> patterns, std::size_t limit) {
    auto matches = impl.memory_services_.patterns->ScanSectionBatch(section, patterns, limit);
    for (std::size_t i{}; i < patterns.size(); ++i)
        MergeOriginalSectionMatches(impl, section, patterns[i], matches[i], limit);
    return matches;
}
}

abi::StatusV1 ScopedPlatformServices::ResolveSignature(
    const ScopedPluginServiceOwner& owner,
    const std::string_view module_name,
    const std::string_view section_name,
    const std::string_view pattern,
    std::uintptr_t* address,
    const bool allow_recovery_io) noexcept {
    if (owner.scope == nullptr || address == nullptr || !IsSafeToken(module_name) ||
        !IsSafeToken(section_name) || !IsText(pattern) || pattern.size() > 1024 ||
        !impl_->memory_services_.memory || !impl_->memory_services_.patterns) {
        return InvalidArgument();
    }
    try {
        const std::wstring module = WideUtf8(module_name);
        if (module.empty()) return InvalidArgument("module name is not UTF-8");
        const auto module_info = impl_->memory_services_.memory->FindModule(module);
        if (!module_info) return Status(abi::kSTATUS_V1_NOT_FOUND, "module is not loaded");
        const auto sections = impl_->memory_services_.memory->EnumerateSections(*module_info);
        const auto section = std::ranges::find_if(sections, [&](const auto& value) {
            return value.name == section_name;
        });
        if (section == sections.end()) return Status(abi::kSTATUS_V1_NOT_FOUND, "section is not loaded");
        const mem::Pattern parsed = impl_->memory_services_.patterns->Parse(pattern);
        auto matches = ScanOriginalSection(*impl_,
            *section, parsed, 2);
        std::shared_ptr<SignatureUpdater> updater;
        std::optional<SignatureScanContext> scan_context;
        if (allow_recovery_io && !owner.state_directory.empty()) {
            if (section->characteristics & IMAGE_SCN_MEM_EXECUTE) {
                updater = impl_->SignatureKnowledge(owner.state_directory);
                scan_context = SignatureScanContext{*module_info, *section,
                    [&](auto target, auto output, auto size) {
                        return impl_->hooks_->ReadOriginalBytes(target, output, size);
                    },
                    [&](auto text, auto limit) {
                        return ScanOriginalSection(*impl_,
                            *section, impl_->memory_services_.patterns->Parse(text), limit);
                    }};
            }
        }
        if (matches.empty() && updater) {
            const auto recovered = updater->Recover(*scan_context, "plugin-signature-v1", pattern);
            if (recovered.instruction != 0) matches.push_back(recovered.instruction);
        }
        if (matches.empty()) return Status(abi::kSTATUS_V1_NOT_FOUND, "signature did not match");
        if (matches.size() != 1) return Status(abi::kSTATUS_V1_CONFLICT, "signature matched multiple targets");
        if (updater) {
            // Knowledge persistence is optional; its failure cannot invalidate
            // an otherwise successful exact signature resolution.
            try {
                static_cast<void>(updater->Learn(
                    *scan_context, "plugin-signature-v1", pattern, matches.front(), {}, true));
            } catch (const std::exception&) {
            }
        }
        *address = matches.front();
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "signature preflight failed");
    }
}

abi::StatusV1 ScopedPlatformServices::ResolveSignatures(
    const ScopedPluginServiceOwner& owner,
    const std::string_view module_name,
    const std::string_view section_name,
    const abi::StringViewV1* patterns,
    const std::uint32_t count,
    std::uint32_t* status_codes,
    std::uintptr_t* addresses,
    const bool allow_recovery_io) noexcept {
    if (count == 0 || count > abi::kSIGNATURE_BATCH_MAX_PATTERNS_V3 ||
        patterns == nullptr || status_codes == nullptr || addresses == nullptr)
        return InvalidArgument("invalid signature batch");
    std::fill_n(status_codes, count, abi::kSTATUS_V1_NOT_FOUND);
    std::fill_n(addresses, count, std::uintptr_t{});
    if (owner.scope == nullptr || !IsSafeToken(module_name) || !IsSafeToken(section_name) ||
        !impl_->memory_services_.memory || !impl_->memory_services_.patterns)
        return InvalidArgument();
    if (!allow_recovery_io)
        return Status(abi::kSTATUS_V1_UNAVAILABLE, "batch resolution requires Lifecycle or Worker");
    try {
        std::vector<mem::Pattern> parsed;
        parsed.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto text = patterns[index].data
                ? std::string_view(patterns[index].data, patterns[index].size) : std::string_view{};
            if (!IsText(text) || text.size() > 1024) return InvalidArgument("invalid signature pattern");
            parsed.push_back(impl_->memory_services_.patterns->Parse(text));
        }
        const std::wstring module = WideUtf8(module_name);
        if (module.empty()) return InvalidArgument("module name is not UTF-8");
        const auto module_info = impl_->memory_services_.memory->FindModule(module);
        if (!module_info) return Status(abi::kSTATUS_V1_NOT_FOUND, "module is not loaded");
        const auto sections = impl_->memory_services_.memory->EnumerateSections(*module_info);
        const auto section = std::ranges::find_if(sections, [&](const auto& value) {
            return value.name == section_name;
        });
        if (section == sections.end()) return Status(abi::kSTATUS_V1_NOT_FOUND, "section is not loaded");
        const auto matches = ScanOriginalSectionBatch(*impl_,*section, parsed, 2);
        std::shared_ptr<SignatureUpdater> updater;
        std::optional<SignatureScanContext> scan_context;
        if (!owner.state_directory.empty() && (section->characteristics & IMAGE_SCN_MEM_EXECUTE)) {
            updater = impl_->SignatureKnowledge(owner.state_directory);
            scan_context = SignatureScanContext{*module_info, *section,
                [&](auto target, auto output, auto size) {
                    return impl_->hooks_->ReadOriginalBytes(target, output, size);
                },
                [&](auto text, auto limit) {
                    return ScanOriginalSection(*impl_,
                        *section, impl_->memory_services_.patterns->Parse(text), limit);
                },
                [&](std::span<const std::string_view> batch_texts, std::size_t limit) {
                    std::vector<mem::Pattern> batch_parsed;
                    batch_parsed.reserve(batch_texts.size());
                    for (const auto item : batch_texts) {
                        batch_parsed.push_back(impl_->memory_services_.patterns->Parse(item));
                    }
                    return ScanOriginalSectionBatch(*impl_,*section, batch_parsed, limit);
                }};
        }
        struct BatchFlushGuard {
            SignatureUpdater* target{};
            explicit BatchFlushGuard(SignatureUpdater* updater_ptr) noexcept : target(updater_ptr) {
                if (target) target->BeginBatch();
            }
            ~BatchFlushGuard() {
                if (target) {
                    try { static_cast<void>(target->EndBatch()); } catch (...) {}
                }
            }
        };
        const BatchFlushGuard batch_guard(updater.get());
        for (std::uint32_t index = 0; index < count; ++index) {
            if (matches[index].size() > 1) {
                status_codes[index] = abi::kSTATUS_V1_CONFLICT;
                continue;
            }
            const auto text = std::string_view(patterns[index].data, patterns[index].size);
            if (matches[index].size() == 1) {
                addresses[index] = matches[index].front();
                status_codes[index] = abi::kSTATUS_V1_OK;
                if (updater) {
                    try {
                        static_cast<void>(updater->Learn(
                            *scan_context, "plugin-signature-v1", text, addresses[index], {}, true));
                    } catch (const std::exception&) {
                    }
                }
            } else if (updater) {
                const auto recovered = updater->Recover(*scan_context, "plugin-signature-v1", text);
                if (recovered.instruction != 0) {
                    addresses[index] = recovered.instruction;
                    status_codes[index] = abi::kSTATUS_V1_OK;
                }
            }
        }
        return Status(abi::kSTATUS_V1_OK);
    } catch (const std::invalid_argument&) {
        return InvalidArgument("signature pattern is invalid");
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "signature batch failed");
    }
}

abi::StatusV1 ScopedPlatformServices::ResolveSignatureLayout(
    const ScopedPluginServiceOwner& owner, const abi::SignatureLayoutRequestV2* request,
    std::uintptr_t* addresses, const std::uint32_t address_count,
    std::uint32_t* offsets, const std::uint32_t offset_count,
    const bool allow_recovery_io) noexcept {
    if (request == nullptr || request->struct_size < sizeof(*request) ||
        request->field_count == 0 || request->field_count > abi::kSIGNATURE_LAYOUT_MAX_FIELDS_V2 ||
        request->witness_count == 0 || request->witness_count > abi::kSIGNATURE_LAYOUT_MAX_WITNESSES_V2 ||
        address_count != request->witness_count || offset_count != request->field_count ||
        addresses == nullptr || offsets == nullptr) return InvalidArgument("invalid layout request or output counts");
    std::fill_n(addresses, address_count, std::uintptr_t{});
    std::fill_n(offsets, offset_count, std::uint32_t{});
    if (owner.scope == nullptr) return InvalidArgument("plugin scope is unavailable");
    if (!allow_recovery_io) return Status(abi::kSTATUS_V1_UNAVAILABLE, "layout resolution requires Lifecycle or Worker");
    if (owner.state_directory.empty() || !impl_->memory_services_.memory || !impl_->memory_services_.patterns)
        return Status(abi::kSTATUS_V1_UNAVAILABLE, "layout resolution requires plugin state and memory services");
    try {
        const auto text = [](abi::StringViewV1 value) {
            return value.data ? std::string_view(value.data, value.size) : std::string_view{};
        };
        const auto module_name = text(request->module_name);
        const auto section_name = text(request->section_name);
        if (!IsSafeToken(module_name) || !IsSafeToken(section_name) ||
            request->fields == nullptr || request->witnesses == nullptr) return InvalidArgument();
        SignatureLayoutDefinition definition;
        std::vector<bool> used(request->field_count);
        for (std::uint32_t i{}; i < request->field_count; ++i) {
            const auto& field = request->fields[i];
            if (field.struct_size < sizeof(field)) return InvalidArgument("layout field is truncated");
            const auto id = text(field.id);
            if (!IsSafeToken(id) ||
                (field.alignment != 1 && field.alignment != 2 && field.alignment != 4 && field.alignment != 8) ||
                field.seed_offset % field.alignment != 0 ||
                std::ranges::any_of(definition.fields, [&](const auto& other) { return other.id == id; }))
                return InvalidArgument("invalid layout field");
            definition.fields.push_back({std::string(id), field.seed_offset, field.alignment});
        }
        for (std::uint32_t i{}; i < request->witness_count; ++i) {
            const auto& witness = request->witnesses[i];
            if (witness.struct_size < sizeof(witness)) return InvalidArgument("layout witness is truncated");
            const auto id = text(witness.id);
            const auto pattern = text(witness.pattern);
            if (!IsSafeToken(id) ||
                !IsText(pattern) || pattern.size() > 1024 || witness.members == nullptr ||
                witness.member_count == 0 || witness.member_count > abi::kSIGNATURE_LAYOUT_MAX_FIELDS_V2 ||
                std::ranges::any_of(definition.witnesses, [&](const auto& other) { return other.id == id; }))
                return InvalidArgument("invalid layout witness");
            static_cast<void>(impl_->memory_services_.patterns->Parse(pattern));
            SignatureLayoutWitness parsed{std::string(id), std::string(pattern), {}};
            for (std::uint32_t j{}; j < witness.member_count; ++j) {
                const auto& member = witness.members[j];
                if (member.struct_size < sizeof(member) || member.field_index >= request->field_count ||
                    (member.width != 1 && member.width != 2 && member.width != 4 && member.width != 8) ||
                    member.access == 0 || (member.access & ~7u) != 0)
                    return InvalidArgument("invalid layout member binding");
                parsed.members.push_back({member.field_index, member.addend, member.width, member.access});
                used[member.field_index] = true;
            }
            definition.witnesses.push_back(std::move(parsed));
        }
        if (std::ranges::any_of(used, [](bool value) { return !value; }))
            return InvalidArgument("each layout field requires a witness");
        const auto module = WideUtf8(module_name);
        if (module.empty()) return InvalidArgument("module name is not UTF-8");
        const auto module_info = impl_->memory_services_.memory->FindModule(module);
        if (!module_info) return Status(abi::kSTATUS_V1_NOT_FOUND, "module is not loaded");
        const auto sections = impl_->memory_services_.memory->EnumerateSections(*module_info);
        const auto section = std::ranges::find_if(sections, [&](const auto& value) { return value.name == section_name; });
        if (section == sections.end() || !(section->characteristics & IMAGE_SCN_MEM_EXECUTE))
            return Status(abi::kSTATUS_V1_NOT_FOUND, "layout witness requires a declared executable section");
        const SignatureScanContext scan_context{*module_info, *section,
            [&](auto target, auto output, auto size) {
                return impl_->hooks_->ReadOriginalBytes(target, output, size);
            },
            [&](auto pattern, auto limit) {
                return ScanOriginalSection(*impl_,*section,
                    impl_->memory_services_.patterns->Parse(pattern), limit);
            },
            [&](std::span<const std::string_view> batch_texts, std::size_t limit) {
                std::vector<mem::Pattern> batch_parsed;
                batch_parsed.reserve(batch_texts.size());
                for (const auto item : batch_texts) {
                    batch_parsed.push_back(impl_->memory_services_.patterns->Parse(item));
                }
                return ScanOriginalSectionBatch(*impl_,*section, batch_parsed, limit);
            }};
        const auto resolved = impl_->SignatureKnowledge(owner.state_directory)->ResolveLayout(scan_context, definition);
        // The SDK copies this message before the next call on this thread.
        auto& diagnostic = g_layout_diagnostic.Get();
        diagnostic = resolved.diagnostic;
        if (!resolved.Ok()) return Status(resolved.conflict ? abi::kSTATUS_V1_CONFLICT : abi::kSTATUS_V1_NOT_FOUND,
            diagnostic.c_str());
        std::copy(resolved.addresses.begin(), resolved.addresses.end(), addresses);
        std::copy(resolved.offsets.begin(), resolved.offsets.end(), offsets);
        return Status(abi::kSTATUS_V1_OK, diagnostic.c_str());
    } catch (const std::invalid_argument&) {
        return InvalidArgument("layout witness pattern is invalid");
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "signature layout resolution failed");
    }
}

namespace {
bool OwnsHookState(const std::shared_ptr<ScopedPlatformServices::Impl::HookState>& state,
                   const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept {
    return state && owner.scope && state->node_id == handle.id &&
        handle.generation == owner.scope->Generation() && SameOwner(state->owner, owner) &&
        state->active.load(std::memory_order_acquire);
}
using ScopedHookInstallation = ScopedPlatformServices::HookInstallation;

ScopedHookInstallation InstallScopedHook(ScopedPlatformServices::Impl& impl, const ScopedPluginServiceOwner& owner,
    TargetKey target, void* detour, std::string label, HookOptions options,
    HookManager::StrategyFactory factory, std::uint32_t method_count, HookCreateInfo& info) {
    auto state = std::make_shared<ScopedPlatformServices::Impl::HookState>();
    state->owner = owner;
    state->target = target.primary;
    state->token = owner.scope->Register(PluginResourceKind::Hook, label,
        [&impl, state] { RemoveHook(impl, state, DefaultHookRemovalDeadline()); });
    if (!state->token) return {Status(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping")};
    bool created{};
    HookBackendError error;
    try {
        {
            std::scoped_lock removal_lock(state->removal_mutex);
            options.scope = owner.scope;
            if (factory)
                created = impl.hooks_->CreateManagedHook(owner.scope->Owner(), owner.scope->Generation(),
                    std::move(label), target, detour, std::move(factory), &info, std::move(options), &error);
            else if (target.kind == HookTargetKind::CodeAddress)
                created = impl.hooks_->CreateHook(owner.scope->Owner(), owner.scope->Generation(),
                    std::move(label), reinterpret_cast<void*>(target.primary), detour, &info, std::move(options), &error);
            else
                created = impl.hooks_->CreatePointerHook(owner.scope->Owner(), owner.scope->Generation(),
                    std::move(label), target, method_count, detour, &info, std::move(options), &error);
            if (created) {
                state->node_id = info.id;
                state->installed = true;
                std::scoped_lock lock(impl.mutex_);
                impl.hooks_by_id_.emplace(info.id, state);
            }
        }
        if (created) return {Status(abi::kSTATUS_V1_OK)};
    } catch (...) {
        if (RemoveHook(impl, state, DefaultHookRemovalDeadline())) owner.scope->Release(state->token);
        throw;
    }
    owner.scope->Release(state->token);
    auto& diagnostic = g_hook_diagnostic.Get();
    diagnostic = error.detail.empty() ? "physical hook could not be installed" : error.detail;
    return {Status(abi::kSTATUS_V1_UNAVAILABLE, diagnostic.c_str()), true};
}
bool ValidHookView(abi::StringViewV1 view, std::size_t maximum) noexcept {
    return view.size <= maximum && (!view.size || (view.data && IsText({view.data,view.size})));
}
}

ScopedPlatformServices::HookInstallation ScopedPlatformServices::InstallStrategyHook(
    const ScopedPluginServiceOwner& owner, TargetKey target, void* detour, std::string label,
    HookOptions options, HookManager::StrategyFactory factory, HookCreateInfo& info) noexcept {
    if (!owner.scope || !target.primary || !detour) return {InvalidArgument()};
    try {
        return InstallScopedHook(*impl_, owner, target, detour, std::move(label),
            std::move(options), std::move(factory), 0, info);
    } catch (...) { return {Status(abi::kSTATUS_V1_FAILED, "hook strategy installation failed")}; }
}

abi::StatusV1 ScopedPlatformServices::RefreshHook(
    const ScopedPluginServiceOwner& owner, const abi::GenerationHandleV1 handle) noexcept {
    try {
        if (!owner.scope || !impl_->hooks_->OwnsHook(handle.id, owner.scope.get(), handle.generation))
            return Status(abi::kSTATUS_V1_NOT_FOUND, "hook handle is stale");
        return impl_->hooks_->RefreshHook(handle.id) ? Status(abi::kSTATUS_V1_OK)
            : Status(abi::kSTATUS_V1_UNAVAILABLE, "dispatch ownership changed");
    } catch (...) { return Status(abi::kSTATUS_V1_FAILED, "hook strategy refresh failed"); }
}

abi::StatusV1 ScopedPlatformServices::ReadOriginalBytes(const ScopedPluginServiceOwner& owner,
    const std::uintptr_t address, const abi::MutableByteSpanV1 destination) noexcept {
    if (!owner.scope || !address || !destination.data || !destination.size) return InvalidArgument();
    return ReadOriginalBytes(address, destination);
}

abi::StatusV1 ScopedPlatformServices::CreateHookV2(
    const ScopedPluginServiceOwner& owner, const abi::HookSpecV2* spec, abi::HookInfoV2* info) noexcept {
    if (!owner.scope || !spec || spec->struct_size < sizeof(*spec) || !info ||
        info->struct_size < sizeof(*info) || !spec->detour ||
        !spec->label.data || !IsSafeToken({spec->label.data,spec->label.size}) ||
        (spec->flags & ~(abi::kHOOK_FLAG_V2_START_ENABLED | abi::kHOOK_FLAG_V2_NO_FOLLOW_JMP)) ||
        !ValidHookView(spec->module_name,1024) || !ValidHookView(spec->secondary_name,1024) ||
        !ValidHookView(spec->symbol_or_pattern,8192))
        return InvalidArgument("hook specification is invalid");
    *info = {sizeof(*info)};
    try {
        TargetKey key{HookTargetKind::CodeAddress,spec->target};
        const auto view = [](abi::StringViewV1 value) { return std::string_view(value.data ? value.data : "", value.size); };
        switch (spec->kind) {
        case abi::kHOOK_V2_FUNCTION: break;
        case abi::kHOOK_V2_EXPORT:
        case abi::kHOOK_V2_IAT: {
            if ((spec->kind == abi::kHOOK_V2_EXPORT && (!spec->module_name.size || !spec->symbol_or_pattern.size)) ||
                (spec->kind == abi::kHOOK_V2_IAT && !spec->secondary_name.size)) return InvalidArgument();
            const auto name = WideUtf8(view(spec->module_name));
            if (spec->module_name.size && name.empty()) return InvalidArgument("module name is not UTF-8");
            const auto module = GetModuleHandleW(name.empty() ? nullptr : name.c_str());
            if (!module) return Status(abi::kSTATUS_V1_NOT_FOUND,"hook module is not loaded");
            if (spec->kind == abi::kHOOK_V2_EXPORT) {
                const std::string symbol(view(spec->symbol_or_pattern));
                key.primary = reinterpret_cast<std::uintptr_t>(GetProcAddress(module,symbol.c_str()));
            } else {
                key.kind = HookTargetKind::PointerSlot;
                key.primary = abc::ResolveImportSlot(reinterpret_cast<std::uintptr_t>(module),
                    view(spec->secondary_name),view(spec->symbol_or_pattern),spec->ordinal_or_index);
            }
            break;
        }
        case abi::kHOOK_V2_SIGNATURE: {
            if (!spec->module_name.size || !spec->symbol_or_pattern.size) return InvalidArgument();
            const auto status = ResolveSignature(owner,view(spec->module_name),view(spec->secondary_name),
                view(spec->symbol_or_pattern),&key.primary);
            if (status.code != abi::kSTATUS_V1_OK) return status;
            break;
        }
        case abi::kHOOK_V2_VTABLE_SLOT: key.kind = HookTargetKind::PointerSlot; break;
        case abi::kHOOK_V2_OBJECT_VTABLE:
            key.kind = HookTargetKind::ObjectVTableSlot; key.secondary = spec->ordinal_or_index;
            if (!spec->vtable_method_count || spec->ordinal_or_index >= spec->vtable_method_count) return InvalidArgument();
            break;
        default: return InvalidArgument("unknown hook kind");
        }
        if (!key.primary) return Status(abi::kSTATUS_V1_NOT_FOUND,"hook target could not be resolved");
        if (key.kind == HookTargetKind::CodeAddress && !IsExecutableAddress(key.primary))
            return Status(abi::kSTATUS_V1_UNAVAILABLE,"hook target is not executable");
        HookCreateInfo created;
        const auto installation = InstallScopedHook(*impl_,owner,key,spec->detour,
            std::string(spec->label.data,spec->label.size),
            {std::clamp(spec->priority,-1000,1000),!(spec->flags & abi::kHOOK_FLAG_V2_NO_FOLLOW_JMP)},
            {},spec->vtable_method_count,created);
        const auto status = installation.status;
        if (status.code != abi::kSTATUS_V1_OK) return status;
        *info = {sizeof(*info),spec->kind,0,created.chain_index,created.resolved_target,created.original,
            {created.id,owner.scope->Generation()}};
        if (spec->flags & abi::kHOOK_FLAG_V2_START_ENABLED) {
            const auto enabled = EnableHook(owner,info->handle);
            if (enabled.code != abi::kSTATUS_V1_OK) {
                static_cast<void>(ReleaseHook(owner,info->handle));
                *info = {sizeof(*info)};
                return enabled;
            }
            info->flags = abi::kHOOK_FLAG_V2_START_ENABLED;
        }
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) { return Status(abi::kSTATUS_V1_FAILED,"hook creation failed"); }
}

abi::StatusV1 ScopedPlatformServices::CreateHook(const ScopedPluginServiceOwner& owner,
    const abi::HookRequestV1* request, std::uintptr_t* original, abi::GenerationHandleV1* handle) noexcept {
    if (!owner.scope || !request || request->struct_size < sizeof(*request) || !original || !handle ||
        !request->target || !request->detour || !request->label.data ||
        !IsSafeToken({request->label.data, request->label.size}))
        return InvalidArgument("hook request is invalid");
    if (request->kind != abi::kHOOK_V1_FUNCTION)
        return Status(abi::kSTATUS_V1_UNAVAILABLE,"V1 hook kind requires a dedicated adapter");
    if (!IsExecutableAddress(request->target))
        return Status(abi::kSTATUS_V1_FAILED, "hook target failed executable preflight");
    try {
        HookCreateInfo created;
        // V1 installs at the requested address, without following a thunk.
        auto installation = InstallScopedHook(*impl_, owner,
            {HookTargetKind::CodeAddress, request->target}, request->detour,
            std::string(request->label.data, request->label.size), {0, false}, {}, 0, created);
        // Preserve V1's distinct scope-admission and physical-failure statuses.
        if (installation.backend_failed) installation.status.code = abi::kSTATUS_V1_CONFLICT;
        if (installation.status.code != abi::kSTATUS_V1_OK) return installation.status;
        *original = created.original;
        *handle = {created.id, owner.scope->Generation()};
        // Publish the original and handle before enabling the callback source.
        const auto enabled = EnableHook(owner, *handle);
        if (enabled.code == abi::kSTATUS_V1_OK) return enabled;
        const auto removed = ReleaseHook(owner, *handle);
        *original = 0;
        *handle = {};
        return Status(removed.code == abi::kSTATUS_V1_OK || removed.code == abi::kSTATUS_V1_NOT_FOUND
            ? abi::kSTATUS_V1_CONFLICT : abi::kSTATUS_V1_FAILED, "hook setup failed");
    } catch (...) { return Status(abi::kSTATUS_V1_FAILED, "hook creation failed"); }
}

abi::StatusV1 ScopedPlatformServices::EnableHook(const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept {
    if (!owner.scope || !impl_->hooks_->OwnsHook(handle.id,owner.scope.get(),handle.generation))
        return Status(abi::kSTATUS_V1_NOT_FOUND,"hook handle is stale");
    return impl_->hooks_->EnableHook(handle.id) ? Status(abi::kSTATUS_V1_OK) : Status(abi::kSTATUS_V1_UNAVAILABLE);
}
abi::StatusV1 ScopedPlatformServices::DisableHook(const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept {
    if (!owner.scope || !impl_->hooks_->OwnsHook(handle.id,owner.scope.get(),handle.generation))
        return Status(abi::kSTATUS_V1_NOT_FOUND,"hook handle is stale");
    return impl_->hooks_->DisableHook(handle.id) ? Status(abi::kSTATUS_V1_OK) : Status(abi::kSTATUS_V1_UNAVAILABLE);
}
abi::StatusV1 ScopedPlatformServices::HookState(const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle,
    abi::HookStateV2* state) noexcept {
    if (!state || state->struct_size < sizeof(*state)) return InvalidArgument();
    if (!owner.scope || !impl_->hooks_->OwnsHook(handle.id,owner.scope.get(),handle.generation))
        return Status(abi::kSTATUS_V1_NOT_FOUND,"hook handle is stale");
    try {
        const auto view = impl_->hooks_->State(handle.id);
        if (!view) return Status(abi::kSTATUS_V1_NOT_FOUND);
        *state = {sizeof(*state),view->enabled ? 1u : 0u,view->chain_index,view->chain_length,view->priority,0,
            view->in_flight,reinterpret_cast<std::uintptr_t>(view->target)};
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) { return Status(abi::kSTATUS_V1_FAILED); }
}
abi::StatusV1 ScopedPlatformServices::ReleaseHook(const ScopedPluginServiceOwner& owner,
    abi::GenerationHandleV1 handle) noexcept {
    std::shared_ptr<Impl::HookState> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = impl_->hooks_by_id_.find(handle.id);
        if (found != impl_->hooks_by_id_.end()) state = found->second;
    }
    if (!OwnsHookState(state,owner,handle)) return Status(abi::kSTATUS_V1_NOT_FOUND,"hook handle is stale");
    if (impl_->hooks_->IsCurrentThreadInHook(handle.id,owner.scope.get()))
        return Status(abi::kSTATUS_V1_CONFLICT,"cannot release a hook inside its callback");
    if (!RemoveHook(*impl_,state,DefaultHookRemovalDeadline()))
        return Status(abi::kSTATUS_V1_TIMEOUT,"hook callback did not drain or physical detach failed");
    owner.scope->Release(state->token);
    return Status(abi::kSTATUS_V1_OK);
}
abi::StatusV1 ScopedPlatformServices::BeginHookCallback(const ScopedPluginServiceOwner& owner,
    abi::GenerationHandleV1 hook, abi::GenerationHandleV1* lease) noexcept {
    return BeginHookCallback(owner.scope.get(),hook,lease);
}
abi::StatusV1 ScopedPlatformServices::BeginHookCallback(const PluginScope* owner,
    abi::GenerationHandleV1 hook, abi::GenerationHandleV1* lease) noexcept {
    if (!lease) return InvalidArgument();
    if (!owner) return Status(abi::kSTATUS_V1_NOT_FOUND, "hook handle is stale");
    *lease = {};
    if (hook.generation != owner->Generation()) return Status(abi::kSTATUS_V1_NOT_FOUND);
    std::uint64_t callback_lease{};
    if (!impl_->hooks_->TryEnterCallback(hook.id,owner,hook.generation,&callback_lease)) {
        try {
            // Classify a rejected admission only on the cold path. A stale
            // handle is NOT_FOUND; an owned generation being stopped is UNAVAILABLE.
            std::scoped_lock lock(impl_->mutex_);
            const auto found = impl_->hooks_by_id_.find(hook.id);
            if (found == impl_->hooks_by_id_.end() || !found->second ||
                found->second->owner.scope.get() != owner ||
                !found->second->active.load(std::memory_order_acquire))
                return Status(abi::kSTATUS_V1_NOT_FOUND, "hook handle is stale");
            return Status(abi::kSTATUS_V1_UNAVAILABLE, "hook callback source is stopping");
        } catch (...) { return Status(abi::kSTATUS_V1_FAILED, "hook callback admission failed"); }
    }
    *lease = {callback_lease, hook.generation};
    return Status(abi::kSTATUS_V1_OK);
}
abi::StatusV1 ScopedPlatformServices::EndHookCallback(const ScopedPluginServiceOwner& owner,
    abi::GenerationHandleV1 lease) noexcept {
    return EndHookCallback(owner.scope.get(),lease);
}
abi::StatusV1 ScopedPlatformServices::EndHookCallback(const PluginScope* owner, abi::GenerationHandleV1 lease) noexcept {
    if (!owner) return InvalidArgument();
    return lease.generation == owner->Generation() && impl_->hooks_->LeaveCallbackLease(lease.id,owner)
        ? Status(abi::kSTATUS_V1_OK) : Status(abi::kSTATUS_V1_NOT_FOUND,"hook callback lease is stale");
}

abi::StatusV1 ScopedPlatformServices::ReadOriginalBytes(std::uintptr_t address,
    abi::MutableByteSpanV1 destination) noexcept {
    if (!address || (!destination.data && destination.size)) return InvalidArgument();
    return impl_->hooks_->ReadOriginalBytes(address, destination.data, destination.size)
        ? Status(abi::kSTATUS_V1_OK) : Status(abi::kSTATUS_V1_UNAVAILABLE, "memory is unreadable");
}

abi::StatusV1 ScopedPlatformServices::ApplyPatch(
    const ScopedPluginServiceOwner& owner,
    const std::uintptr_t address,
    const abi::ByteSpanV1 replacement,
    const std::string_view label,
    abi::GenerationHandleV1* handle) noexcept {
    if (owner.scope == nullptr || handle == nullptr || replacement.data == nullptr || replacement.size == 0 ||
        replacement.size > kMaximumConfigBytes || !IsPatchableRange(address, replacement.size) ||
        (!label.empty() && !IsSafeToken(label)) || !impl_->memory_services_.memory) {
        return InvalidArgument("patch request failed preflight");
    }
    try {
        {
            std::scoped_lock lock(impl_->mutex_);
            const bool conflict = std::any_of(impl_->patches_.begin(), impl_->patches_.end(), [&](const auto& entry) {
                const auto& state = entry.second;
                return state && state->active.load(std::memory_order_acquire) &&
                    RangesOverlap(address, replacement.size, state->address, state->original.size());
            });
            if (conflict) return Status(abi::kSTATUS_V1_CONFLICT, "patch range conflicts with a tracked patch");
        }
        const auto original = impl_->memory_services_.memory->ReadMemory(address, replacement.size);
        if (!original || original->size() != replacement.size) {
            return Status(abi::kSTATUS_V1_FAILED, "patch target could not be read");
        }
        auto state = std::make_shared<Impl::PatchState>();
        state->owner = owner;
        state->address = address;
        state->original = *original;
        state->token = owner.scope->Register(
            PluginResourceKind::Patch,
            "patch:" + (label.empty() ? std::to_string(address) : std::string(label)),
            [this, state] { RemovePatch(*impl_, state); });
        if (state->token == 0) return Status(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
        if (!impl_->memory_services_.memory->PatchMemory(address, replacement.data, replacement.size)) {
            static_cast<void>(owner.scope->Release(state->token));
            return Status(abi::kSTATUS_V1_FAILED, "patch target could not be written");
        }
        state->applied = true;
        {
            std::scoped_lock lock(impl_->mutex_);
            impl_->patches_.emplace(state->token, state);
        }
        *handle = {state->token, owner.scope->Generation()};
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        return Status(abi::kSTATUS_V1_FAILED, "patch application failed");
    }
}

abi::StatusV1 ScopedPlatformServices::ReleasePatch(
    const ScopedPluginServiceOwner& owner, const abi::GenerationHandleV1 handle) noexcept {
    std::shared_ptr<Impl::PatchState> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = impl_->patches_.find(handle.id);
        if (found != impl_->patches_.end()) state = found->second;
    }
    if (!Owns(state, owner, handle)) return Status(abi::kSTATUS_V1_NOT_FOUND, "patch handle is stale");
    return owner.scope->Release(handle.id)
        ? Status(abi::kSTATUS_V1_OK)
        : Status(abi::kSTATUS_V1_NOT_FOUND, "patch handle is stale");
}

bool ScopedPlatformServices::RevokeScope(
    const ScopedPluginServiceOwner& owner,
    const std::chrono::steady_clock::time_point deadline,
    const ScopedPlatformRevokePhase phase) noexcept {
    if (owner.scope == nullptr) return true;
    std::vector<std::shared_ptr<Impl::HookState>> hooks;
    std::vector<std::uint64_t> other_tokens;
    try {
        std::scoped_lock lock(impl_->mutex_);
        const auto collect = [&](const auto& map) {
            for (const auto& [token, state] : map) {
                if (state && SameOwner(state->owner, owner)) other_tokens.push_back(token);
            }
        };
        if (phase == ScopedPlatformRevokePhase::Final) {
            collect(impl_->configs_);
            collect(impl_->game_stop_cleanups_);
        }
        collect(impl_->self_tests_);
        collect(impl_->tasks_);
        collect(impl_->commands_);
        collect(impl_->notifications_);
        collect(impl_->patches_);
        for (const auto& [token, state] : impl_->hooks_by_id_) {
            if (state && SameOwner(state->owner, owner)) hooks.push_back(state);
        }
    } catch (const std::bad_alloc&) {
        // Nothing has been detached yet. Keep the generation intact for the caller.
        return false;
    }
    std::sort(hooks.begin(), hooks.end(), [](const auto& left, const auto& right) {
        return left->token > right->token;
    });
    bool hooks_revoked = true;
    if (!hooks.empty()) {
        if (phase == ScopedPlatformRevokePhase::PreStop) {
            // Stop callback publication now, but keep each native handle and
            // its ledger record available to the plugin's on_stop callback.
            hooks_revoked = impl_->hooks_ != nullptr && impl_->hooks_->DisableOwner(
                owner.scope->Owner(), owner.scope->Generation());
        } else {
            hooks_revoked = impl_->hooks_ != nullptr && impl_->hooks_->RemoveOwner(
                owner.scope->Owner(), owner.scope->Generation(), RemainingUntil(deadline));
            if (hooks_revoked) {
                for (const auto& state : hooks) {
                    {
                        std::scoped_lock lock(state->removal_mutex);
                        state->installed = false;
                    }
                    state->active.store(false, std::memory_order_release);
                    static_cast<void>(owner.scope->Release(state->token));
                }
                std::scoped_lock lock(impl_->mutex_);
                for (const auto& state : hooks) {
                    impl_->hooks_by_id_.erase(state->node_id);
                }
            }
        }
    }
    std::sort(other_tokens.begin(), other_tokens.end(), std::greater<>());
    other_tokens.erase(std::unique(other_tokens.begin(), other_tokens.end()), other_tokens.end());
    for (const std::uint64_t token : other_tokens) {
        static_cast<void>(owner.scope->Release(token));
    }
    return hooks_revoked;
}

ABC_NAMESPACE_END
