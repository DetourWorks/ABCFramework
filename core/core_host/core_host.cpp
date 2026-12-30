#include <abc/core_host/core_host.hpp>

#include <abc/adapter_service_registry.hpp>
#include <abc/brand_abi_aliases.hpp>
#include <abc/path_utf8.hpp>
#include <abc/plugin_ui_bridge.hpp>
#include <abc/service_graph_diagnostics.hpp>

#include <cctype>
#include <chrono>
#include <fstream>
#include <new>
#include <string_view>
#include <system_error>
#include <utility>

extern "C" IMAGE_DOS_HEADER __ImageBase;

ABC_NAMESPACE_BEGIN
namespace {

std::wstring WideAscii(std::string_view value) {
    std::wstring out;
    out.reserve(value.size());
    for (const char ch : value) out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
    return out;
}

std::wstring LowerBrandW() {
    std::wstring out;
    const std::string_view brand(ABC_BRAND_PASCAL);
    out.reserve(brand.size());
    for (const char ch : brand) {
        out.push_back(static_cast<wchar_t>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::filesystem::path ModulePath(HMODULE module) {
    if (module == nullptr) return {};
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return {};
    path.resize(length);
    return path;
}

DWORD CurrentExceptionError() noexcept {
    try {
        throw;
    } catch (const std::bad_alloc&) {
        return ERROR_NOT_ENOUGH_MEMORY;
    } catch (const std::filesystem::filesystem_error&) {
        return ERROR_PATH_NOT_FOUND;
    } catch (const std::system_error&) {
        return ERROR_GEN_FAILURE;
    } catch (...) {
        return ERROR_UNHANDLED_EXCEPTION;
    }
}

LogLevel MapMinimumLogLevel(PlatformMinimumLogLevel level) noexcept {
    switch (level) {
    case PlatformMinimumLogLevel::Trace: return LogLevel::Trace;
    case PlatformMinimumLogLevel::Debug: return LogLevel::Debug;
    case PlatformMinimumLogLevel::Info: return LogLevel::Info;
    case PlatformMinimumLogLevel::Warning: return LogLevel::Warning;
    case PlatformMinimumLogLevel::Error: return LogLevel::Error;
    }
    return LogLevel::Info;
}

RuntimeStartContext NormalizeStartContext(const CoreStartRequest& request) {
    RuntimeStartContext context;
    context.bootstrap_abi_version = request.bootstrap_abi_version;
    context.bootstrap_type = request.bootstrap_type;
    context.bootstrap_module = request.bootstrap_module;
    context.game_module = request.game_module != nullptr
        ? request.game_module : GetModuleHandleW(nullptr);
    context.external_stop_event = request.external_stop_event;

    if (request.runtime_root != nullptr && request.runtime_root[0] != L'\0') {
        context.runtime_root = request.runtime_root;
    } else {
        const auto self_path = ModulePath(request.core_module != nullptr
            ? request.core_module
            : reinterpret_cast<HMODULE>(&__ImageBase));
        context.runtime_root = self_path.empty()
            ? std::filesystem::current_path()
            : self_path.parent_path();
    }
    if (request.log_directory != nullptr && request.log_directory[0] != L'\0') {
        context.log_directory = request.log_directory;
    } else {
        context.log_directory = context.runtime_root / L"logs";
    }
    return context;
}

std::string BuildRuntimeStatusJson(
    const std::shared_ptr<CoreHostContext>& context,
    const std::shared_ptr<CoreHostSpec>& spec) {
    const auto session = context->session.lock();
    const auto services = context->services.lock();
    const auto plugins = context->PluginHostSnapshot();
    nlohmann::json status{
        {"ok", true},
        {"pid", GetCurrentProcessId()},
        {"product", ABC_BRAND_PASCAL},
        {"version", abi::kSDK_VERSION_STRING},
        {"commit", spec->source_commit},
        {"dirty", spec->source_dirty},
        {"game", context->config.game_id.empty() ? spec->default_game_id : context->config.game_id},
        {"runtimeRoot", PathToUtf8(context->runtime_root)},
        {"logDirectory", PathToUtf8(context->log_directory)},
        {"embeddedPlatform", context->config.platform_embedded},
        {"pluginCount", plugins != nullptr ? plugins->PluginsSummary().size() : std::size_t{0}},
        {"runtimeState", session != nullptr ? static_cast<std::uint32_t>(session->Snapshot().state) : 0U},
    };
    if (spec->enrich_runtime_status) {
        spec->enrich_runtime_status(status, *context);
    }
    if (services != nullptr) {
        status["services"] = nlohmann::json::parse(
            SerializeServiceGraphSnapshotJson(services->Snapshot()), nullptr, false);
    }
    return status.dump();
}

PlatformDiagnostics BuildBasePlatformDiagnostics(
    const std::shared_ptr<CoreHostContext>& context,
    const std::shared_ptr<CoreHostSpec>& spec) {
    PlatformDiagnostics diagnostics;
    diagnostics.hook_manager = context->hooks;
    diagnostics.translator = context->translator;
    diagnostics.runtime_version = abi::kSDK_VERSION_STRING;
    diagnostics.runtime_root = context->runtime_root;
    diagnostics.log_file = context->runtime_root / (LowerBrandW() + L"-platform.log");
    diagnostics.logger = context->logger;
    diagnostics.service_graph = [context] {
        if (const auto graph = context->services.lock()) return graph->Snapshot();
        return ServiceGraphSnapshot{};
    };
    diagnostics.hooks = [context] {
        return context->hooks != nullptr ? context->hooks->Snapshot() : std::vector<HookRecordView>{};
    };
    diagnostics.repository_snapshot = [context] {
        return context->repository != nullptr
            ? context->repository->Snapshot()
            : RepositoryCoordinatorSnapshot{};
    };
    diagnostics.repository_refresh = [context] {
        return context->repository != nullptr
            ? context->repository->Refresh()
            : RepositoryOperationSubmission{false, 0, "repository coordinator unavailable"};
    };
    diagnostics.repository_install = [context](std::string_view id, std::string_view version) {
        return context->repository != nullptr
            ? context->repository->InstallPlugin(id, version)
            : RepositoryOperationSubmission{false, 0, "repository coordinator unavailable"};
    };
    diagnostics.repository_uninstall = [context](std::string_view id) {
        return context->repository != nullptr
            ? context->repository->UninstallPlugin(id)
            : RepositoryOperationSubmission{false, 0, "repository coordinator unavailable"};
    };
    diagnostics.repository_config = [context] {
        return context->repository != nullptr
            ? context->repository->Configuration()
            : PluginRepositoryConfig{};
    };
    diagnostics.repository_configure = [context](const PluginRepositoryConfig& config) {
        return context->repository != nullptr
            ? context->repository->Configure(config)
            : RepositoryOperationSubmission{false, 0, "repository coordinator unavailable"};
    };
    diagnostics.settings_snapshot = [context] {
        return context->settings != nullptr
            ? context->settings->Snapshot()
            : PlatformSettingsSnapshot{};
    };
    diagnostics.settings_apply = [context](const PlatformSettingsApplyRequest& request) {
        if (context->settings == nullptr) return PlatformSettingsApplyResult{};
        auto result = context->settings->Apply(request);
        if (result.Applied() && context->logger != nullptr) {
            static_cast<void>(context->logger->Reconfigure(
                MapMinimumLogLevel(result.snapshot.values.diagnostics_log_level),
                result.snapshot.values.diagnostics_ring_capacity));
        }
        return result;
    };
    diagnostics.settings_record_route = [context](std::string_view route) {
        return context->settings != nullptr && context->settings->RecordLastRoute(route);
    };
    diagnostics.settings_record_notice_scroll = [context](std::uint32_t version) {
        return context->settings != nullptr && context->settings->RecordNoticeScrollCompletion(version);
    };
    diagnostics.settings_record_notice = [context](std::uint32_t version) {
        return context->settings != nullptr && context->settings->RecordNoticeAcceptance(version);
    };
    BindPlatformDispatchers(diagnostics, context->session);
    if (spec->configure_platform_diagnostics) {
        spec->configure_platform_diagnostics(diagnostics, *context);
    }
    return diagnostics;
}

std::shared_ptr<ServiceGraph> BuildServiceGraph(
    const std::shared_ptr<CoreHostContext>& context,
    const std::shared_ptr<CoreHostSpec>& spec) {
    auto graph = std::make_shared<ServiceGraph>();
    context->services = graph;
    const std::wstring lower_brand = LowerBrandW();

    static_cast<void>(graph->Register({
        .id = "runtime.logger",
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Lifecycle,
        .start = [context, lower_brand](std::stop_token) -> DWORD {
            std::error_code error;
            std::filesystem::create_directories(context->log_directory, error);
            std::filesystem::create_directories(context->runtime_root / L"state", error);

            StructuredLoggerOptions options;
            options.max_file_size_bytes = 16ULL * 1024ULL * 1024ULL;
            options.retained_archive_count = 4;
            options.retention_directories = {context->log_directory};
            context->logger = std::make_shared<StructuredLogger>(std::move(options));
            static_cast<void>(context->logger->Start(
                context->log_directory / (lower_brand + L"-runtime.jsonl")));

            context->crash_reporter = std::make_unique<CrashReporter>(
                CrashReporterOptions{context->log_directory / L"dumps", abi::kSDK_VERSION_STRING});
            static_cast<void>(context->crash_reporter->Install());

            context->Log(LogLevel::Info, "runtime.started",
                std::string(ABC_BRAND_PASCAL) + " runtime starting version=" +
                    std::string(abi::kSDK_VERSION_STRING));
            return ERROR_SUCCESS;
        },
        .stop = [context]() {
            if (context->crash_reporter != nullptr) {
                context->crash_reporter->Uninstall();
                context->crash_reporter.reset();
            }
            if (context->logger != nullptr) {
                static_cast<void>(context->logger->Flush(std::chrono::seconds(2)));
                static_cast<void>(context->logger->Stop());
            }
        },
    }));

    static_cast<void>(graph->Register({
        .id = "runtime.settings",
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Lifecycle,
        .required_dependencies = {{"runtime.logger", 1}},
        .start = [context, spec](std::stop_token) -> DWORD {
            const auto ini_path = context->runtime_root / L"config" / ABC_BRAND_CONFIG_INI_W;
            context->config = AnalyzerConfig::Load(ini_path);
            if (context->config.game_id.empty()) {
                context->config.game_id = spec->default_game_id;
            }
            if (context->config.pipe_prefix.empty()) {
                context->config.pipe_prefix = !spec->default_pipe_prefix.empty()
                    ? spec->default_pipe_prefix : WideAscii(ABC_BRAND_PASCAL);
            }
            context->settings = std::make_shared<PlatformSettingsStore>(context->runtime_root);
            static_cast<void>(context->settings->Start());
            const auto snap = context->settings->Snapshot();
            if (snap.ready && context->logger != nullptr) {
                static_cast<void>(context->logger->Reconfigure(
                    MapMinimumLogLevel(snap.values.diagnostics_log_level),
                    snap.values.diagnostics_ring_capacity));
            }
            const auto lang = snap.ready
                ? snap.values.interface_language
                : context->config.platform_language;
            const auto locale = ResolveUserLocale(lang).locale;
            context->translator = LoadHostCatalog(
                locale, context->runtime_root / L"locales" / L"host").translator;
            return ERROR_SUCCESS;
        },
        .stop = [context]() {
            context->settings.reset();
        },
    }));

    static_cast<void>(graph->Register({
        .id = "runtime.web",
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Lifecycle,
        .required_dependencies = {{"runtime.settings", 1}},
        .start = [context, spec](std::stop_token) -> DWORD {
            context->websocket = std::make_shared<WebSocketServer>(spec->websocket_port);
            if (context->websocket->Start()) {
                static_cast<void>(ProcessAdapterServices().Publish(
                    abi::kWEBSOCKET_SERVICE_V1_ID,
                    abi::kWEBSOCKET_SERVICE_V1_VERSION,
                    context->websocket->Service()));
            }
            context->web = std::make_shared<WebServer>(
                [context](std::string owner, std::uint64_t generation, std::function<void()> task) {
                    const auto session = context->session.lock();
                    if (session == nullptr) return false;
                    return static_cast<bool>(session->Dispatchers().Post(
                        ExecutionDomain::Worker, std::move(owner), generation, std::move(task)));
                });
            if (context->web->Start()) {
                static_cast<void>(ProcessAdapterServices().Publish(
                    kWebProviderId, 1, context->web->Provider()));
            }
            return ERROR_SUCCESS;
        },
        .stop = [context]() {
            if (context->web != nullptr) {
                static_cast<void>(ProcessAdapterServices().Revoke(
                    kWebProviderId, context->web->Provider()));
                context->web->Stop();
                context->web.reset();
            }
            if (context->websocket != nullptr) {
                static_cast<void>(ProcessAdapterServices().Revoke(
                    abi::kWEBSOCKET_SERVICE_V1_ID, context->websocket->Service()));
                context->websocket->Stop();
                context->websocket.reset();
            }
        },
    }));

    if (spec->register_services) {
        spec->register_services(*graph, context);
    }

    static_cast<void>(graph->Register({
        .id = "runtime.repository",
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Worker,
        .required_dependencies = {{"runtime.settings", 1}},
        .start = [context](std::stop_token) -> DWORD {
            RepositoryCoordinatorOptions options;
            options.runtime_root = context->runtime_root;
            options.configuration_file = context->runtime_root / L"config" / L"plugin-repositories.json";
            options.plugin_directory = context->config.plugin_directory.is_absolute()
                ? context->config.plugin_directory
                : context->runtime_root / context->config.plugin_directory;
            options.game = context->config.game_id;
            options.api_major = abi::kPLUGIN_API_V1_MAJOR;
            options.automatic_refresh = true;
            context->repository = std::make_shared<RepositoryCoordinator>(std::move(options));
            static_cast<void>(context->repository->Start());
            return ERROR_SUCCESS;
        },
        .stop = [context]() {
            if (context->repository != nullptr) {
                context->repository->Stop();
                context->repository.reset();
            }
        },
    }));

    std::vector<ServiceDependency> plugin_deps{
        {"runtime.settings", 1},
        {"runtime.web", 1},
    };
    if (!spec->engine_service_id.empty()) {
        plugin_deps.push_back({spec->engine_service_id, 1});
    }

    static_cast<void>(graph->Register({
        .id = "runtime.plugins",
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Lifecycle,
        .required_dependencies = std::move(plugin_deps),
        .start = [context, spec](std::stop_token) -> DWORD {
            const auto plugin_dir = context->config.plugin_directory.is_absolute()
                ? context->config.plugin_directory
                : context->runtime_root / context->config.plugin_directory;

            PluginHostOptions host_options;
            if (spec->configure_plugin_host) {
                spec->configure_plugin_host(host_options, *context);
            }

            const PluginCallbackBudgets budgets{
                context->config.update_slow_milliseconds,
                context->config.draw_slow_milliseconds,
            };
            auto plugins = std::make_shared<PluginManager>(
                context->runtime_root,
                plugin_dir,
                context->memory_services,
                budgets,
                context->logger,
                [session = context->session](
                    std::string owner, std::uint64_t generation, std::function<void()> callback) -> bool {
                    const auto runtime = session.lock();
                    if (runtime == nullptr || !callback) return false;
                    return static_cast<bool>(runtime->Dispatchers().Post(
                        ExecutionDomain::Lifecycle,
                        std::move(owner), generation, std::move(callback)));
                },
                [session = context->session](
                    std::string owner, std::uint64_t generation, std::function<void()> task) -> bool {
                    const auto runtime = session.lock();
                    if (runtime == nullptr || !task) return false;
                    return static_cast<bool>(runtime->Dispatchers().Post(
                        ExecutionDomain::Worker,
                        std::move(owner), generation, std::move(task)));
                },
                [session = context->session](
                    std::uint32_t affinity,
                    std::string owner, std::uint64_t generation, std::function<void()> callback) -> bool {
                    const auto runtime = session.lock();
                    if (runtime == nullptr || !callback) return false;
                    ExecutionDomain domain = ExecutionDomain::Worker;
                    switch (affinity) {
                    case abi::kIPC_AFFINITY_V1_LIFECYCLE:
                        domain = ExecutionDomain::Lifecycle;
                        break;
                    case abi::kIPC_AFFINITY_V1_GAME:
                        domain = ExecutionDomain::Game;
                        break;
                    case abi::kIPC_AFFINITY_V1_RENDER:
                        domain = ExecutionDomain::Render;
                        break;
                    default:
                        domain = ExecutionDomain::Worker;
                        break;
                    }
                    return static_cast<bool>(runtime->Dispatchers().Post(
                        domain, std::move(owner), generation, std::move(callback)));
                },
                std::unique_ptr<HookBackend>{},
                context->hooks,
                std::move(host_options),
                &CreatePluginUiServices);
            plugins->SetTranslator(context->translator);
            plugins->SetQueuedCallbackCanceller(
                [session = context->session](std::string_view owner, std::uint64_t generation) {
                    if (const auto runtime = session.lock()) {
                        static_cast<void>(runtime->Dispatchers().CancelOwnerGeneration(owner, generation));
                    }
                });
            plugins->SetGameStopInvoker(
                [session = context->session](
                    std::function<void()> operation, std::chrono::milliseconds timeout) -> std::uint32_t {
                    const auto runtime = session.lock();
                    if (runtime == nullptr) return ERROR_NOT_READY;
                    return runtime->Dispatchers().Invoke(
                        ExecutionDomain::Game, std::move(operation), timeout);
                });
            BindPluginDispatchers(*plugins, context->session);
            if (spec->on_plugins_loaded) {
                spec->on_plugins_loaded(*plugins, *context);
            }
            plugins->LoadAll();
            const std::size_t count = plugins->Plugins().size();
            context->PublishPluginHost(std::move(plugins));
            context->Log(LogLevel::Info, "plugin.host.ready",
                "plugin_host=ready count=" + std::to_string(count));
            return ERROR_SUCCESS;
        },
        .stop = [context]() {
            if (auto plugins = context->TakePluginHost()) {
                static_cast<void>(plugins->StopForRuntime(std::chrono::seconds(2)));
            }
        },
    }));

    static_cast<void>(graph->Register({
        .id = "runtime.diagnostics_pipe",
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Lifecycle,
        .required_dependencies = {{"runtime.plugins", 1}},
        .start = [context, spec](std::stop_token) -> DWORD {
            AnalyzerOptions analyzer_options;
            analyzer_options.runtime_status = [context, spec] {
                return BuildRuntimeStatusJson(context, spec);
            };
            analyzer_options.memory_services = context->memory_services;
            if (spec->configure_analyzer) {
                spec->configure_analyzer(analyzer_options, *context);
            }

            auto analyzer = std::make_shared<Analyzer>(
                context->runtime_root, context->config, std::move(analyzer_options));
            const std::wstring pipe_name =
                L"\\\\.\\pipe\\LOCAL\\" + context->config.pipe_prefix + L"-" +
                std::to_wstring(GetCurrentProcessId());
            context->diagnostic_pipe = std::make_shared<DiagnosticPipeService>(
                PipeServiceOptions{std::move(analyzer), pipe_name});
            const DWORD prepared = context->diagnostic_pipe->Prepare();
            if (prepared != ERROR_SUCCESS) {
                context->Log(LogLevel::Warning, "diagnostics.pipe.prepare_failed",
                    "pipe_prepare_error=" + std::to_string(prepared));
            }
            return ERROR_SUCCESS;
        },
        .stop = [context]() {
            if (context->diagnostic_pipe != nullptr) {
                context->diagnostic_pipe->Stop();
                context->diagnostic_pipe.reset();
            }
        },
    }));

    return graph;
}

}  // namespace

std::shared_ptr<PluginManager> CoreHostContext::PluginHostSnapshot() const {
    std::scoped_lock lock(plugins_mutex);
    return plugins;
}

void CoreHostContext::PublishPluginHost(std::shared_ptr<PluginManager> manager) {
    std::scoped_lock lock(plugins_mutex);
    plugins = std::move(manager);
}

std::shared_ptr<PluginManager> CoreHostContext::TakePluginHost() {
    std::scoped_lock lock(plugins_mutex);
    return std::exchange(plugins, {});
}

void CoreHostContext::Log(
    LogLevel level,
    std::string event_id,
    std::string message,
    LogThreadDomain domain) const noexcept {
    try {
        std::ofstream(log_directory / (LowerBrandW() + L"-runtime.log"), std::ios::app)
            << "pid=" << GetCurrentProcessId() << ' ' << message << '\n';
        if (logger == nullptr) return;
        LogDetails details;
        details.thread_domain = domain;
        details.event_id = std::move(event_id);
        static_cast<void>(logger->Log(level, "runtime", std::move(message), std::move(details)));
    } catch (...) {
    }
}

CoreHostApp::CoreHostApp()
    : process_hook_ledger_(std::make_shared<ResourceLedger>()),
      process_hooks_(std::make_shared<HookManager>(
          CreateMinHookBackend(), process_hook_ledger_)) {}

CoreHostApp::~CoreHostApp() {
    static_cast<void>(RequestStop());
    static_cast<void>(WaitForStop(5000));
}

DWORD CoreHostApp::Start(const CoreStartRequest& request, CoreHostSpec spec) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (session_ != nullptr) {
            return ERROR_ALREADY_EXISTS;
        }
        DWORD claim_error = ERROR_SUCCESS;
        if (!process_claim_.Acquire(&claim_error)) {
            return claim_error == ERROR_SUCCESS ? ERROR_ALREADY_EXISTS : claim_error;
        }

        auto shared_spec = std::make_shared<CoreHostSpec>(std::move(spec));
        const auto start_context = NormalizeStartContext(request);
        auto context = std::make_shared<CoreHostContext>();
        context->runtime_root = start_context.runtime_root;
        context->log_directory = start_context.log_directory;
        context->game_module = start_context.game_module;
        context->memory_services = CreateCoreMemoryServices();
        context->hooks = process_hooks_;

        auto services = BuildServiceGraph(context, shared_spec);

        RuntimeSessionOptions options;
        options.services = std::move(services);
        options.stop_plugins = [context](std::chrono::milliseconds timeout) -> DWORD {
            if (const auto plugins = context->PluginHostSnapshot()) {
                return plugins->StopForRuntime(timeout) ? ERROR_SUCCESS : ERROR_TIMEOUT;
            }
            return ERROR_SUCCESS;
        };
        options.on_stopped = [this](RuntimeSessionSnapshot snapshot) {
            std::scoped_lock stop_lock(mutex_);
            last_snapshot_ = snapshot;
            process_claim_.Release();
        };
        if (shared_spec->on_shutdown) {
            options.shutdown = [context, shared_spec] {
                shared_spec->on_shutdown(*context);
            };
        }

        options.workers.push_back({
            "diagnostics-pipe",
            [context](std::stop_token stop_token) -> DWORD {
                if (context->diagnostic_pipe == nullptr) return ERROR_SUCCESS;
                return context->diagnostic_pipe->Run(stop_token);
            },
        });

        if (shared_spec->run_platform) {
            options.workers.push_back({
                "platform-ui",
                [context, shared_spec](std::stop_token stop_token) -> DWORD {
                    if (!context->config.platform_enabled) return ERROR_SUCCESS;
                    const auto plugins = context->PluginHostSnapshot();
                    if (plugins == nullptr) return ERROR_SUCCESS;
                    auto diagnostics = BuildBasePlatformDiagnostics(context, shared_spec);
                    shared_spec->run_platform(*context, std::move(diagnostics), plugins, stop_token);
                    return ERROR_SUCCESS;
                },
            });
        }

        if (shared_spec->configure_session) {
            shared_spec->configure_session(options, context);
        }

        auto session = std::make_shared<RuntimeSession>(start_context, std::move(options));
        context->session = session;
        const DWORD started = session->Start();
        if (started != ERROR_SUCCESS) {
            last_snapshot_ = session->Snapshot();
            process_claim_.Release();
            return started;
        }
        session_ = std::move(session);
        return ERROR_SUCCESS;
    } catch (...) {
        process_claim_.Release();
        return CurrentExceptionError();
    }
}

DWORD CoreHostApp::RequestStop() noexcept {
    try {
        std::shared_ptr<RuntimeSession> session;
        {
            std::scoped_lock lock(mutex_);
            session = session_;
        }
        if (session == nullptr) return ERROR_NOT_READY;
        session->RequestStop();
        return ERROR_SUCCESS;
    } catch (...) {
        return CurrentExceptionError();
    }
}

RuntimeSessionSnapshot CoreHostApp::Snapshot() const noexcept {
    try {
        std::scoped_lock lock(mutex_);
        return session_ != nullptr ? session_->Snapshot() : last_snapshot_;
    } catch (...) {
        return last_snapshot_;
    }
}

DWORD CoreHostApp::WaitForStop(DWORD timeout_ms) noexcept {
    try {
        std::shared_ptr<RuntimeSession> session;
        {
            std::scoped_lock lock(mutex_);
            session = session_;
        }
        if (session == nullptr) return ERROR_SUCCESS;
        if (!session->WaitForStop(std::chrono::milliseconds(timeout_ms))) {
            return ERROR_TIMEOUT;
        }
        session->Join();
        {
            std::scoped_lock lock(mutex_);
            if (session_ == session) {
                last_snapshot_ = session->Snapshot();
                session_.reset();
            }
        }
        return ERROR_SUCCESS;
    } catch (...) {
        return CurrentExceptionError();
    }
}

ABC_NAMESPACE_END
