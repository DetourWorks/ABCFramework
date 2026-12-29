#include <abc/brand_config.hpp>
#include <abc/path_utf8.hpp>
/* PluginHost implementation.
 *
 * The lifecycle below is the contract in the public plugin ABI, enforced rather than
 * documented:
 *
 *   Load   : LoadLibrary -> GetProcAddress("the branded V1 entry") -> validate api
 *            major -> check the descriptor was filled in -> on_load
 *   Start  : on_start
 *   Stop   : FreezeCallbackSources -> BeginStop(drain) -> RevokeAllExcept(Task)
 *            -> on_stop (holding a lifecycle lease) -> RevokeAll
 *   Unload : require zero in-flight callbacks -> on_unload -> FreeLibrary
 *
 * Why RevokeAllExcept(Task) before on_stop: a plugin's on_stop is itself scheduled as a
 * task in a real dispatcher, so revoking the task category first would revoke the very
 * thing that is about to run.  Everything else -- hooks, subscriptions, textures, UI --
 * is torn down first, so by the time on_stop runs the plugin has nothing left to
 * clean up except the task it is running on.
 */
#include "abc/plugin_host.hpp"

#include <abc/plugin_module_loader.hpp>

#include <Windows.h>

#include <algorithm>
#include <cstring>
#include <cstddef>
#include <optional>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace {

bool IsLoadableFile(const std::filesystem::path& path) {
    // Not a security boundary -- just a sanity check that the path exists and is a
    // file, so a typo reports as "not found" instead of a bare loader error code.
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

template<class Callback>
bool InvokePlugin(Callback&& callback, std::string& error, const char* operation) {
    try {
        std::forward<Callback>(callback)();
        return true;
    } catch (...) {
        error = operation;
        return false;
    }
}

}  // namespace

const char* PluginStateName(PluginState state) noexcept {
    switch (state) {
        case PluginState::Discovered: return "discovered";
        case PluginState::Loaded: return "loaded";
        case PluginState::Started: return "started";
        case PluginState::Stopping: return "stopping";
        case PluginState::Stopped: return "stopped";
        case PluginState::Failed: return "failed";
    }
    return "unknown";
}

struct PluginHost::Loaded {
    PluginRecord record;
    std::unique_ptr<IPluginModule> module;
    abi::PluginDescriptorV1 descriptor{};
    abi::HostApiV1 host_api{};
    std::shared_ptr<PluginScope> scope;
    void* context{};
    bool unloaded{};
    bool stop_callback_pending{};
    std::optional<std::string> error_before_retry;
    bool stop_callback_failed{};
    bool unload_callback_failed{};

    void ReportRetry(std::string& host_error, std::string error) {
        // Repeated shutdown attempts must not replace the original callback failure.
        if (!error_before_retry) error_before_retry.emplace(std::move(record.last_error));
        record.last_error = std::move(error);
        host_error = record.last_error;
    }

    void FinishRetry(std::string& host_error) {
        if (!error_before_retry) return;
        if (host_error == record.last_error) host_error.clear();
        record.last_error = std::move(*error_before_retry);
        error_before_retry.reset();
    }
};

PluginHost::PluginHost(std::shared_ptr<IPluginModuleLoader> module_loader, PluginLoadPolicy load_policy)
    : ledger_(std::make_shared<ResourceLedger>()),
      module_loader_(module_loader ? std::move(module_loader) : std::make_shared<Win32LoadLibraryPluginModuleLoader>()),
      load_policy_(std::move(load_policy)) {}
PluginHost::~PluginHost() {
    // Best effort: a plugin that will not stop is left loaded rather than forced out.
    // Unmapping with a live callback is a crash; leaking a module at process exit is
    // not.  The asymmetry is the point.
    for (auto& plugin : plugins_) {
        if (!plugin->unloaded) {
            Stop(plugin->record.id, std::chrono::milliseconds(200));
            if (!Unload(plugin->record.id, std::chrono::milliseconds(200)) &&
                plugin->module) {
                static_cast<void>(plugin.release());
            }
        }
    }
}

void PluginHost::SetHostApi(const abi::HostApiV1& api) {
    api_ = api;
    api_.struct_size = static_cast<uint32_t>(sizeof(abi::HostApiV1));
    api_.api_major = static_cast<uint16_t>(abi::kPLUGIN_API_V1_MAJOR);
    api_.api_minor = static_cast<uint16_t>(abi::kPLUGIN_API_V1_MINOR);
}

PluginHost::Loaded* PluginHost::Get(std::string_view id) {
    for (auto& plugin : plugins_) {
        if (plugin && plugin->record.id == id) {
            return plugin.get();
        }
    }
    return nullptr;
}

const PluginHost::Loaded* PluginHost::Get(std::string_view id) const {
    for (const auto& plugin : plugins_) {
        if (plugin && plugin->record.id == id) {
            return plugin.get();
        }
    }
    return nullptr;
}

std::string PluginHost::Load(const std::filesystem::path& dll_path) {
    last_error_.clear();
    if (!IsLoadableFile(dll_path)) {
        last_error_ = "plugin file not found: " + PathToUtf8(dll_path);
        return {};
    }

    auto mapped = module_loader_->Load(dll_path);
    if (!mapped.Ok()) {
        last_error_ = "module load failed: " + mapped.error;
        return {};
    }

    auto loaded = std::make_unique<Loaded>();
    loaded->module = std::move(mapped.module);
    loaded->record.path = dll_path;
    loaded->record.generation = next_generation_++;
    loaded->host_api = api_;
    const auto reject = [&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        if (loaded->scope) {
            loaded->scope->FreezeCallbackSources();
            if (!loaded->scope->BeginStop(std::chrono::seconds(5))) {
                static_cast<void>(loaded.release());
                return;
            }
            loaded->scope->RevokeAll();
        }
        if (loaded->module && !loaded->module->Unload(deadline)) {
            // Retain the complete generation, including its borrowed API table.
            static_cast<void>(loaded.release());
        }
    };
    auto entry = reinterpret_cast<abi::PluginEntryV1Fn>(
        loaded->module->ExportAddress(ABC_BRAND_ENTRY_V1));
    if (entry == nullptr) {
        // Report the missing symbol rather than the module name: "this DLL is not a
        // branded plugin" is the actionable statement, and it is the common mistake.
        last_error_ = std::string("missing export ") + ABC_BRAND_ENTRY_V1;
        reject();
        return {};
    }

    // The host fills the prefix in before the plugin runs, exactly as the contract in
    // the SDK header says.  A plugin that assumes these are already set by itself would
    // be unable to detect an ABI mismatch.
    loaded->descriptor = abi::PluginDescriptorV1{};
    loaded->descriptor.struct_size = static_cast<uint32_t>(sizeof(abi::PluginDescriptorV1));
    loaded->descriptor.api_major = static_cast<uint16_t>(abi::kPLUGIN_API_V1_MAJOR);
    loaded->descriptor.api_minor = static_cast<uint16_t>(abi::kPLUGIN_API_V1_MINOR);

    abi::StatusV1 status{};
    if (!InvokePlugin([&] { status = entry(&loaded->descriptor); }, last_error_,
        "plugin entry raised an exception")) {
        reject();
        return {};
    }
    if (status.code != abi::kSTATUS_V1_OK) {
        last_error_ = "entry point returned status ";
        last_error_ += std::to_string(status.code);
        reject();
        return {};
    }
    constexpr std::size_t minimum_descriptor = offsetof(abi::PluginDescriptorV1, on_draw) +
        sizeof(loaded->descriptor.on_draw);
    if (loaded->descriptor.struct_size < minimum_descriptor ||
        loaded->descriptor.api_minor > abi::kPLUGIN_API_V1_MINOR) {
        last_error_ = "plugin descriptor version or size is unsupported";
        reject();
        return {};
    }

    // A plugin that returns OK but leaves the identity or on_load empty is malformed.
    // Checking here (rather than trusting the OK) keeps a null on_load from becoming a
    // call through a null pointer two steps later.
    if (loaded->descriptor.id.data == nullptr || loaded->descriptor.id.size == 0) {
        last_error_ = "plugin reported no id";
        reject();
        return {};
    }
    if (loaded->descriptor.on_load == nullptr) {
        last_error_ = "plugin reported no on_load";
        reject();
        return {};
    }
    // Major mismatch is fatal and is checked BEFORE on_load: a plugin compiled against
    // a different major has a different descriptor layout, so anything it does now is
    // already reading the wrong memory.
    if (loaded->descriptor.api_major != abi::kPLUGIN_API_V1_MAJOR) {
        last_error_ = "plugin api major " + std::to_string(loaded->descriptor.api_major) +
                      " != host " + std::to_string(abi::kPLUGIN_API_V1_MAJOR);
        reject();
        return {};
    }

    loaded->record.id.assign(loaded->descriptor.id.data, loaded->descriptor.id.size);
    if (loaded->descriptor.name.data != nullptr) {
        loaded->record.name.assign(loaded->descriptor.name.data, loaded->descriptor.name.size);
    }
    if (loaded->descriptor.version.data != nullptr) {
        loaded->record.version.assign(loaded->descriptor.version.data,
                                      loaded->descriptor.version.size);
    }
    if (loaded->descriptor.author.data != nullptr) {
        loaded->record.author.assign(loaded->descriptor.author.data,
                                     loaded->descriptor.author.size);
    }

    if (load_policy_) {
        auto error = load_policy_(loaded->record.id, loaded->record.version);
        if (!error.empty()) {
            last_error_ = std::move(error);
            reject();
            return {};
        }
    }
    const auto* previous = Get(loaded->record.id);
    if (previous != nullptr && !previous->unloaded) {
        last_error_ = "duplicate plugin id: " + loaded->record.id;
        reject();
        return {};
    }

    loaded->scope = std::make_shared<PluginScope>(
        ledger_, loaded->record.id, loaded->record.generation);

    abi::StatusV1 load_status{};
    if (!InvokePlugin([&] { load_status = loaded->descriptor.on_load(&loaded->host_api, &loaded->context); },
        last_error_, "plugin on_load raised an exception")) {
        reject();
        return {};
    }
    if (load_status.code != abi::kSTATUS_V1_OK) {
        last_error_ = "on_load failed with status " + std::to_string(load_status.code);
        loaded->record.state = PluginState::Failed;
        loaded->record.last_error = last_error_;
        // on_unload is NOT called after a failed on_load: the plugin never reached a
        // state where it could have acquired anything, and the SDK contract says so.
        reject();
        return {};
    }

    loaded->record.state = PluginState::Loaded;
    const std::string id = loaded->record.id;
    // Keep the previous stopped record until its replacement has loaded.
    if (previous != nullptr) {
        std::erase_if(plugins_, [previous](const auto& item) { return item.get() == previous; });
    }
    plugins_.push_back(std::move(loaded));
    return id;
}

bool PluginHost::Start(std::string_view id) {
    Loaded* plugin = Get(id);
    if (plugin == nullptr || plugin->unloaded) {
        last_error_ = "no such plugin";
        return false;
    }
    if (plugin->stop_callback_failed || plugin->unload_callback_failed ||
        (plugin->scope && plugin->scope->SourcesFrozen())) {
        last_error_ = "plugin generation is stopping";
        return false;
    }
    if (plugin->record.state == PluginState::Started) {
        return true;
    }
    plugin->stop_callback_pending = true;
    if (plugin->descriptor.on_start == nullptr) {
        plugin->record.state = PluginState::Started;
        return true;
    }
    abi::StatusV1 status{};
    if (!InvokePlugin([&] { status = plugin->descriptor.on_start(plugin->context); },
        plugin->record.last_error, "plugin on_start raised an exception")) {
        plugin->record.state = PluginState::Failed;
        last_error_ = plugin->record.last_error;
        return false;
    }
    if (status.code != abi::kSTATUS_V1_OK) {
        plugin->record.state = PluginState::Failed;
        plugin->record.last_error = "on_start status " + std::to_string(status.code);
        last_error_ = plugin->record.last_error;
        return false;
    }
    plugin->record.last_error.clear();
    last_error_.clear();
    plugin->record.state = PluginState::Started;
    return true;
}

PluginStopReport PluginHost::Stop(std::string_view id, std::chrono::milliseconds deadline) {
    PluginStopReport report;
    Loaded* plugin = Get(id);
    if (plugin == nullptr || plugin->unloaded) {
        return report;
    }
    if (plugin->stop_callback_failed || plugin->unload_callback_failed) return report;
    if (plugin->record.state == PluginState::Stopped) {
        report.stopped = true;
        report.drained = true;
        return report;
    }

    deadline = (std::max)(deadline, std::chrono::milliseconds::zero());
    const bool retrying_stop = plugin->record.state == PluginState::Stopping;
    plugin->record.state = PluginState::Stopping;
    if (plugin->scope) {
        // 1. No new ordinary callbacks.  Anything already inside is still running and
        //    is what the drain below waits for.
        plugin->scope->FreezeCallbackSources();
        // 2. Wait, but only for as long as we were given.
        report.drained = plugin->scope->BeginStop(deadline);
        report.in_flight_at_timeout = plugin->scope->InFlightCallbacks();
        if (!report.drained) {
            plugin->ReportRetry(last_error_,
                    "plugin callbacks did not drain before stop: " + plugin->record.id);
            return report;
        }
        // 3. Tear down everything except the task category: on_stop is itself about to
        //    run as a task, and revoking it would revoke the callback we are calling.
        report.revoked = plugin->scope->RevokeAllExcept(PluginResourceKind::Task);
    }

    if (plugin->stop_callback_pending && plugin->descriptor.on_stop != nullptr) {
        // The lifecycle lease is what makes on_stop legal after the freeze.  Holding it
        // means a concurrent Unload cannot see "zero in flight" and free the DLL while
        // this callback is still on the stack.
        PluginScope::CallbackLease lease;
        if (plugin->scope) {
            lease = plugin->scope->AcquireLifecycleLease(plugin->record.generation);
            if (!lease) {
                plugin->ReportRetry(last_error_,
                        "plugin stop lifecycle lease is unavailable: " + plugin->record.id);
                return report;
            }
        }
        abi::StatusV1 status{};
        const auto timeout_ms = static_cast<uint32_t>((std::min)(
            deadline.count(), static_cast<std::int64_t>(UINT32_MAX)));
        const bool called = InvokePlugin([&] { status = plugin->descriptor.on_stop(
            plugin->context, timeout_ms); },
            plugin->record.last_error, "plugin on_stop raised an exception");
        if (!called || status.code != abi::kSTATUS_V1_OK) {
            if (called) {
                plugin->record.last_error = "on_stop status " + std::to_string(status.code);
            }
            last_error_ = plugin->record.last_error;
            plugin->stop_callback_failed = true;
            plugin->record.state = PluginState::Failed;
            return report;
        }
    }
    plugin->stop_callback_pending = false;

    if (plugin->scope) {
        // 4. Anything it registered during on_stop also goes, so the ledger is empty
        //    before Unload is allowed to consider the DLL releasable.
        report.revoked += plugin->scope->RevokeAll();
    }
    if (retrying_stop) plugin->FinishRetry(last_error_);
    plugin->record.state = PluginState::Stopped;
    report.stopped = true;
    return report;
}

bool PluginHost::Unload(std::string_view id, std::chrono::milliseconds deadline) {
    Loaded* plugin = Get(id);
    if (plugin == nullptr || plugin->unloaded) {
        last_error_ = "no such plugin";
        return false;
    }
    if (plugin->stop_callback_failed || plugin->unload_callback_failed) return false;
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto available = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now);
    const auto unload_deadline = deadline >= available ? Clock::time_point::max()
        : now + (std::max)(deadline, std::chrono::milliseconds::zero());
    if (plugin->record.state != PluginState::Stopped && !Stop(id, deadline).stopped) return false;

    // The last gate.  If something is still executing it is almost always a plugin that
    // spawned its own thread and called back after on_stop returned; freeing the module
    // now would be a use-after-free, so refuse and say so.
    if (plugin->scope) {
        const std::size_t in_flight = plugin->scope->InFlightCallbacks();
        if (in_flight != 0) {
            plugin->ReportRetry(last_error_, "refusing to unload " + plugin->record.id + ": " +
                          std::to_string(in_flight) + " callback(s) still in flight");
            return false;
        }
    }

    if (plugin->module && !plugin->module->QuiesceThreads(unload_deadline)) {
        plugin->ReportRetry(last_error_, "plugin image threads did not quiesce: " + plugin->record.id);
        return false;
    }
    if (plugin->descriptor.on_unload != nullptr) {
        if (!InvokePlugin([&] { plugin->descriptor.on_unload(plugin->context); },
            plugin->record.last_error, "plugin on_unload raised an exception")) {
            last_error_ = plugin->record.last_error;
            plugin->unload_callback_failed = true;
            plugin->record.state = PluginState::Failed;
            return false;
        }
    }
    plugin->context = nullptr;
    plugin->descriptor = abi::PluginDescriptorV1{};

    if (plugin->module != nullptr) {
        if (!plugin->module->Unload(unload_deadline)) {
            plugin->ReportRetry(last_error_, "plugin image threads did not quiesce: " + plugin->record.id);
            plugin->record.state = PluginState::Failed;
            return false;
        }
        plugin->module.reset();
    }
    plugin->unloaded = true;
    plugin->FinishRetry(last_error_);
    plugin->record.state = PluginState::Stopped;
    return true;
}

void PluginHost::Update(double delta_seconds) {
    for (auto& plugin : plugins_) {
        if (plugin->unloaded || plugin->record.state != PluginState::Started) {
            continue;
        }
        if (plugin->descriptor.on_update == nullptr) {
            continue;
        }
        // Leases make the plugin's own execution visible to Stop/Unload.  Without them
        // a stop could observe zero in-flight callbacks in the middle of this call.
        PluginScope::CallbackLease lease;
        if (plugin->scope) {
            lease = plugin->scope->AcquireCallback(plugin->record.generation);
            if (!lease) {
                continue;  // frozen: stop is in progress, do not call in
            }
        }
        if (!InvokePlugin([&] { plugin->descriptor.on_update(plugin->context, delta_seconds); },
            plugin->record.last_error, "plugin on_update raised an exception")) {
            plugin->record.state = PluginState::Failed;
            if (plugin->scope) plugin->scope->FreezeCallbackSources();
        }
    }
}

void PluginHost::Draw(const abi::UiServiceV1* ui) {
    for (auto& plugin : plugins_) {
        if (plugin->unloaded || plugin->record.state != PluginState::Started) {
            continue;
        }
        if (plugin->descriptor.on_draw == nullptr) {
            continue;
        }
        PluginScope::CallbackLease lease;
        if (plugin->scope) {
            lease = plugin->scope->AcquireCallback(plugin->record.generation);
            if (!lease) {
                continue;
            }
        }
        if (!InvokePlugin([&] { plugin->descriptor.on_draw(plugin->context, ui); },
            plugin->record.last_error, "plugin on_draw raised an exception")) {
            plugin->record.state = PluginState::Failed;
            if (plugin->scope) plugin->scope->FreezeCallbackSources();
        }
    }
}

std::vector<PluginRecord> PluginHost::Plugins() const {
    std::vector<PluginRecord> out;
    out.reserve(plugins_.size());
    for (const auto& plugin : plugins_) {
        out.push_back(plugin->record);
    }
    return out;
}

const PluginRecord* PluginHost::Find(std::string_view id) const {
    const Loaded* plugin = Get(id);
    return plugin ? &plugin->record : nullptr;
}

ABC_NAMESPACE_END
