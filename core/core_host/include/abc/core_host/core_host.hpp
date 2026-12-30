#pragma once

#include <abc/analyzer.hpp>
#include <abc/brand_config.hpp>
#include <abc/config.hpp>
#include <abc/core_host/core_instance_claim.hpp>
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
#include <abc/web_server.hpp>
#include <abc/websocket_server.hpp>

#include <Windows.h>
#include <nlohmann/json.hpp>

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
    HMODULE core_module{};
    HMODULE bootstrap_module{};
    HMODULE game_module{};
    const wchar_t* runtime_root{};
    const wchar_t* log_directory{};
    HANDLE external_stop_event{};
};

struct CoreHostContext final {
    std::filesystem::path runtime_root;
    std::filesystem::path log_directory;
    HMODULE game_module{};
    AnalyzerConfig config;
    std::shared_ptr<const Translator> translator;
    CoreMemoryServices memory_services;
    std::shared_ptr<HookManager> hooks;
    std::unique_ptr<CrashReporter> crash_reporter;
    std::shared_ptr<StructuredLogger> logger;
    std::shared_ptr<PlatformSettingsStore> settings;
    std::shared_ptr<WebSocketServer> websocket;
    std::shared_ptr<WebServer> web;
    std::shared_ptr<RepositoryCoordinator> repository;
    std::shared_ptr<DiagnosticPipeService> diagnostic_pipe;
    std::weak_ptr<RuntimeSession> session;
    std::weak_ptr<ServiceGraph> services;
    mutable std::mutex plugins_mutex;
    std::shared_ptr<PluginManager> plugins;

    [[nodiscard]] std::shared_ptr<PluginManager> PluginHostSnapshot() const;
    void PublishPluginHost(std::shared_ptr<PluginManager> manager);
    [[nodiscard]] std::shared_ptr<PluginManager> TakePluginHost();

    void Log(
        LogLevel level,
        std::string event_id,
        std::string message,
        LogThreadDomain domain = LogThreadDomain::Lifecycle) const noexcept;
};

struct CoreHostSpec final {
    std::string default_game_id;
    std::wstring default_pipe_prefix;
    std::string source_commit;
    bool source_dirty{};
    std::uint16_t websocket_port{14546U};
    // Optional engine service ID registered in register_services that runtime.plugins depends on.
    std::string engine_service_id;

    std::function<void(ServiceGraph&, std::shared_ptr<CoreHostContext>)> register_services;
    std::function<void(PluginHostOptions&, CoreHostContext&)> configure_plugin_host;
    std::function<void(PluginManager&, CoreHostContext&)> on_plugins_loaded;
    std::function<void(AnalyzerOptions&, CoreHostContext&)> configure_analyzer;
    std::function<void(nlohmann::json&, CoreHostContext&)> enrich_runtime_status;
    std::function<void(PlatformDiagnostics&, CoreHostContext&)> configure_platform_diagnostics;
    std::function<void(
        CoreHostContext&,
        PlatformDiagnostics,
        std::shared_ptr<PluginManager>,
        std::stop_token)> run_platform;
    std::function<void(RuntimeSessionOptions&, std::shared_ptr<CoreHostContext>)> configure_session;
    std::function<void(CoreHostContext&)> on_shutdown;
};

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

private:
    mutable std::mutex mutex_;
    CoreInstanceClaim process_claim_;
    std::shared_ptr<ResourceLedger> process_hook_ledger_;
    std::shared_ptr<HookManager> process_hooks_;
    std::shared_ptr<RuntimeSession> session_;
    RuntimeSessionSnapshot last_snapshot_{};
};

ABC_NAMESPACE_END
