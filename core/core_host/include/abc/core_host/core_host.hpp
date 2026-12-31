#pragma once

#include <abc/analyzer.hpp>
#include <abc/brand_config.hpp>
#include <abc/config.hpp>
#include <abc/core_instance_claim.hpp>
#include <abc/crash_reporter.hpp>
#include <abc/diagnostic_pipe_service.hpp>
#include <abc/hook_manager.hpp>
#include <abc/i18n.hpp>
#include <abc/pattern_service.hpp>
#include <abc/platform_host.hpp>
#include <abc/platform_settings.hpp>
#include <abc/plugin_manager.hpp>
#include <abc/repository_coordinator.hpp>
#include <abc/runtime_session.hpp>
#include <abc/service_graph.hpp>
#include <abc/structured_logger.hpp>
#include <abc/telemetry.hpp>
#include <abc/web_server.hpp>
#include <abc/websocket_server.hpp>

#include <Windows.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <vector>

ABC_NAMESPACE_BEGIN

struct CoreStartRequest final {
    std::uint32_t bootstrap_abi_version{};
    std::uint32_t bootstrap_type{};
    std::uint32_t flags{};
    HMODULE core_module{};
    HMODULE bootstrap_module{};
    HMODULE game_module{};
    const wchar_t* runtime_root{};
    const wchar_t* log_directory{};
    HANDLE external_stop_event{};
};

struct CoreServiceNames final {
    std::string logger{"runtime.logger"};
    std::string config{"runtime.settings"};
    std::string websocket;
    std::string web;
    std::string repository{"runtime.repository"};
    std::string plugins{"runtime.plugins"};
    std::string pipe{"runtime.diagnostics_pipe"};
};

struct CoreHostPaths final {
    std::wstring default_runtime_subdir;
    std::filesystem::path ini_relative_path;
    std::filesystem::path crash_dumps_relative_path{L"crashes"};
    std::wstring runtime_log_name;
    std::wstring runtime_jsonl_name;
    std::wstring platform_log_name;
};

struct CoreHostContext final {
    std::filesystem::path runtime_root;
    std::filesystem::path log_directory;
    HMODULE core_module{};
    HMODULE game_module{};
    std::uint32_t start_flags{};
    std::uint32_t bootstrap_type{};
    AnalyzerConfig config;
    std::shared_ptr<const Translator> translator;
    CoreMemoryServices memory_services;
    std::shared_ptr<HookManager> hooks;
    std::unique_ptr<CrashReporter> crash_reporter;
    std::shared_ptr<StructuredLogger> logger;
    std::shared_ptr<TelemetryClient> telemetry;
    std::shared_ptr<PlatformSettingsStore> settings;
    std::shared_ptr<WebSocketServer> websocket;
    std::shared_ptr<WebServer> web;
    std::shared_ptr<RepositoryCoordinator> repository;
    std::shared_ptr<DiagnosticPipeService> diagnostic_pipe;
    std::weak_ptr<RuntimeSession> session;
    std::weak_ptr<ServiceGraph> services;
    std::string repository_diagnostics{
        "{\"schemaVersion\":1,\"state\":\"unavailable\",\"reason\":\"not-started\"}"};
    std::string profile_diagnostics{"null"};
    std::string plugin_stop_diagnostics{"[]"};
    mutable std::mutex plugins_mutex;
    mutable std::mutex log_mutex;
    std::shared_ptr<PluginManager> plugins;

    [[nodiscard]] std::shared_ptr<PluginManager> PluginHostSnapshot() const;
    void PublishPluginHost(std::shared_ptr<PluginManager> manager);
    [[nodiscard]] std::shared_ptr<PluginManager> TakePluginHost();

    void Log(
        LogLevel level,
        std::string event_id,
        std::string message,
        LogThreadDomain domain = LogThreadDomain::Lifecycle) const noexcept;

    [[nodiscard]] std::wstring RuntimeLogPath() const;
    [[nodiscard]] std::wstring RuntimeJsonlPath() const;
    [[nodiscard]] std::wstring PlatformLogPath() const;

    std::wstring runtime_log_name_;
    std::wstring runtime_jsonl_name_;
    std::wstring platform_log_name_;
};

using PluginManagerFactory = std::function<std::shared_ptr<PluginManager>(
    CoreHostContext&,
    const std::filesystem::path& plugin_directory,
    PluginCallbackBudgets budgets,
    HotkeyDispatcher lifecycle_dispatcher,
    UiResourceWorkerDispatcher worker_dispatcher,
    IpcPost ipc_post,
    PluginHostOptions host_options)>;

struct CoreHostSpec final {
    std::string default_game_id;
    std::wstring default_pipe_prefix;
    std::string source_commit;
    bool source_dirty{};
    // 0 selects WebSocketServer's default port.
    std::uint16_t websocket_port{0};
    // Optional engine service ID registered in register_services that plugins depends on
    // when plugin_dependencies is empty.
    std::string engine_service_id;

    CoreServiceNames service_names;
    CoreHostPaths paths;
    std::vector<ServiceDependency> plugin_dependencies;
    std::vector<ServiceDependency> pipe_dependencies;
    std::vector<ServiceDependency> web_dependencies;
    std::vector<ServiceDependency> repository_dependencies;

    bool separate_logger_service{true};
    bool prefer_settings_language{true};
    bool enable_telemetry{true};
    bool enable_plugin_cache_sweeper{true};
    bool enable_runtime_health_worker{true};
    std::chrono::seconds plugin_stop_timeout{2};
    std::uint32_t allowed_start_flags{0};

    std::function<DWORD(const CoreStartRequest&, const std::filesystem::path& runtime_root,
        const std::shared_ptr<HookManager>& hooks)> before_session_start;
    std::function<void(CoreHostContext&)> after_directories_ready;
    std::function<void(CoreHostContext&)> adjust_config;
    std::function<void(CoreHostContext&)> on_runtime_started;
    std::function<std::wstring(const CoreHostContext&)> resolve_pipe_name;
    std::function<std::string(const std::shared_ptr<CoreHostContext>&,
        const std::weak_ptr<ServiceGraph>&)> build_runtime_status;
    std::function<void(ServiceGraph&, std::shared_ptr<CoreHostContext>)> register_services;
    std::function<void(PluginHostOptions&, CoreHostContext&)> configure_plugin_host;
    PluginManagerFactory create_plugin_manager;
    std::function<void(PluginManager&, CoreHostContext&)> on_plugins_loaded;
    std::function<bool(const PluginManager*)> is_platform_quarantined;
    std::function<void(AnalyzerOptions&, CoreHostContext&)> configure_analyzer;
    std::function<void(nlohmann::json&, CoreHostContext&)> enrich_runtime_status;
    std::function<void(PlatformDiagnostics&, CoreHostContext&)> configure_platform_diagnostics;
    std::function<DWORD(
        CoreHostContext&,
        PlatformDiagnostics,
        std::shared_ptr<PluginManager>,
        std::stop_token)> run_platform;
    std::function<void(CoreHostContext&, std::string_view runtime_state)> write_diagnostics_summary;
    std::function<void(RuntimeSessionOptions&, std::shared_ptr<CoreHostContext>)> configure_session;
    std::function<void(CoreHostContext&)> on_shutdown;
};

[[nodiscard]] DWORD ValidateCoreStartRequest(
    const CoreStartRequest& request,
    std::uint32_t expected_struct_size,
    std::uint32_t actual_struct_size,
    std::uint32_t expected_abi_version,
    std::uint32_t max_bootstrap_type,
    std::uint32_t allowed_flags = 0) noexcept;

class CoreHostApp final {
public:
    CoreHostApp();
    ~CoreHostApp();

    CoreHostApp(const CoreHostApp&) = delete;
    CoreHostApp& operator=(const CoreHostApp&) = delete;

    [[nodiscard]] DWORD Start(const CoreStartRequest& request, CoreHostSpec spec) noexcept;
    [[nodiscard]] DWORD RequestStop() noexcept;
    [[nodiscard]] RuntimeSessionSnapshot Snapshot() const noexcept;
    [[nodiscard]] DWORD WaitForStop(DWORD timeout_ms) noexcept;
    [[nodiscard]] const std::shared_ptr<HookManager>& ProcessHooks() const noexcept {
        return process_hooks_;
    }

private:
    void ArchiveStoppedSessionLocked();

    mutable std::mutex mutex_;
    CoreInstanceClaim process_claim_;
    bool starting_{};
    std::shared_ptr<ResourceLedger> process_hook_ledger_;
    std::shared_ptr<HookManager> process_hooks_;
    std::shared_ptr<RuntimeSession> session_;
    RuntimeSessionSnapshot last_snapshot_{};
};

ABC_NAMESPACE_END
