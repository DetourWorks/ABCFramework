#include <abc/core_host/core_host.hpp>

#include <abc/adapter_service_registry.hpp>
#include <abc/brand_abi_aliases.hpp>
#include <abc/path_utf8.hpp>
#include <abc/plugin_shadow_store.hpp>
#include <abc/plugin_ui_bridge.hpp>
#include <abc/service_graph_diagnostics.hpp>

#include <cctype>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <new>
#include <sstream>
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

std::string EscapeJson(std::string_view value) {
    std::string result;
    result.reserve(value.size() + 8);
    for (const unsigned char character : value) {
        switch (character) {
        case '\\': result += "\\\\"; break;
        case '"': result += "\\\""; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default:
            if (character < 0x20) result += '?';
            else result.push_back(static_cast<char>(character));
            break;
        }
    }
    return result;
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

RuntimeStartContext NormalizeStartContext(
    const CoreStartRequest& request, const CoreHostSpec& spec) {
    RuntimeStartContext context;
    context.bootstrap_abi_version = request.bootstrap_abi_version;
    context.bootstrap_type = request.bootstrap_type;
    context.bootstrap_module = request.bootstrap_module;
    context.game_module = request.game_module != nullptr
        ? request.game_module : GetModuleHandleW(nullptr);
    context.external_stop_event = request.external_stop_event;

    if (request.runtime_root != nullptr && request.runtime_root[0] != L'\0') {
        context.runtime_root = request.runtime_root;
    } else if (request.bootstrap_module != nullptr && !spec.paths.default_runtime_subdir.empty()) {
        context.runtime_root = ModulePath(request.bootstrap_module).parent_path() /
            spec.paths.default_runtime_subdir;
    } else {
        const auto self_path = ModulePath(request.core_module != nullptr
            ? request.core_module
            : reinterpret_cast<HMODULE>(&__ImageBase));
        context.runtime_root = self_path.empty()
            ? std::filesystem::current_path()
            : self_path.parent_path();
    }
    if (context.runtime_root.empty()) {
        throw std::filesystem::filesystem_error("runtime root is unavailable", std::error_code{});
    }
    context.runtime_root = std::filesystem::absolute(context.runtime_root);

    if (request.log_directory != nullptr && request.log_directory[0] != L'\0') {
        context.log_directory = std::filesystem::absolute(request.log_directory);
    } else {
        context.log_directory = context.runtime_root / L"logs";
    }
    return context;
}

std::string BuildDefaultRuntimeStatusJson(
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

void RegisterServiceOrThrow(ServiceGraph& graph, ServiceDescriptor descriptor, const char* label) {
    const DWORD result = graph.Register(std::move(descriptor));
    if (result != ERROR_SUCCESS) {
        throw std::system_error(static_cast<int>(result), std::system_category(), label);
    }
}

void StartLoggerAndCrashReporter(
    const std::shared_ptr<CoreHostContext>& context,
    const CoreHostSpec& spec) {
    const auto platform_settings = context->settings != nullptr
        ? context->settings->Snapshot() : PlatformSettingsSnapshot{};

    std::string logger_failure{"startup exception"};
    try {
        StructuredLoggerOptions options;
        if (platform_settings.ready) {
            options.ring_capacity = platform_settings.values.diagnostics_ring_capacity;
            options.minimum_level = MapMinimumLogLevel(platform_settings.values.diagnostics_log_level);
        }
        options.max_file_size_bytes = 16ULL * 1024ULL * 1024ULL;
        options.retained_archive_count = 4;
        options.retention_directories = {context->log_directory, context->runtime_root};
        options.retention.max_age = std::chrono::hours{24 * 3};
        options.retention.max_total_bytes = 48ULL * 1024ULL * 1024ULL;
        auto logger = std::make_shared<StructuredLogger>(std::move(options));
        if (logger->Start(context->log_directory / context->runtime_jsonl_name_)) {
            context->logger = std::move(logger);
        } else if (const auto failure = logger->LastError()) {
            logger_failure = "operation=" +
                std::to_string(static_cast<unsigned>(failure->operation)) +
                " code=" + std::to_string(failure->code.value()) +
                " message=" + failure->message;
        }
    } catch (const std::exception& exception) {
        logger_failure = exception.what();
    } catch (...) {
    }
    if (context->logger == nullptr) {
        std::ofstream(context->log_directory / context->runtime_log_name_, std::ios::app)
            << "pid=" << GetCurrentProcessId() << " structured_logger=disabled error="
            << logger_failure << '\n';
    }

    if (context->hooks != nullptr) {
        context->hooks->SetErrorReporter(
            [weak = std::weak_ptr<StructuredLogger>(context->logger)](
                const HookBackendError& error) {
                if (const auto logger = weak.lock()) {
                    LogDetails details;
                    details.event_id = "hook.backend_failure";
                    details.fields = {
                        {"code", std::to_string(static_cast<unsigned>(error.code))},
                        {"ip", std::to_string(error.ip)}};
                    static_cast<void>(logger->Log(
                        error.code == HookBackendError::Code::OwnershipLost
                            ? LogLevel::Warning : LogLevel::Error,
                        "hook", error.detail, std::move(details)));
                }
            });
    }

    if (spec.after_directories_ready) {
        spec.after_directories_ready(*context);
    }

    const auto crash_dir = spec.paths.crash_dumps_relative_path.is_absolute()
        ? spec.paths.crash_dumps_relative_path
        : context->runtime_root / spec.paths.crash_dumps_relative_path;
    auto crash_reporter = std::make_unique<CrashReporter>(
        CrashReporterOptions{crash_dir, abi::kSDK_VERSION_STRING});
    std::string crash_error;
    if (!crash_reporter->Install(&crash_error)) {
        context->Log(LogLevel::Warning, "crash_reporter.disabled",
            "crash_reporter=disabled error=" + crash_error);
    } else {
        context->crash_reporter = std::move(crash_reporter);
    }
}

DWORD InitializeCoreConfigAndServices(
    const std::shared_ptr<CoreHostContext>& context,
    const CoreHostSpec& spec,
    std::stop_token stop_token) {
    if (stop_token.stop_requested()) return ERROR_CANCELLED;

    std::error_code error;
    std::filesystem::create_directories(context->runtime_root / L"plugins", error);
    if (error) return ERROR_CANNOT_MAKE;
    std::filesystem::create_directories(context->log_directory, error);
    if (error) return ERROR_CANNOT_MAKE;
    std::filesystem::create_directories(context->runtime_root / L"state", error);
    if (error) return ERROR_CANNOT_MAKE;
    std::filesystem::create_directories(context->runtime_root / L"config", error);
    if (error) return ERROR_CANNOT_MAKE;

    context->settings = std::make_shared<PlatformSettingsStore>(context->runtime_root);
    static_cast<void>(context->settings->Start());
    const auto settings_snapshot = context->settings->Snapshot();

    if (!spec.separate_logger_service) {
        StartLoggerAndCrashReporter(context, spec);
    } else if (settings_snapshot.ready && context->logger != nullptr) {
        static_cast<void>(context->logger->Reconfigure(
            MapMinimumLogLevel(settings_snapshot.values.diagnostics_log_level),
            settings_snapshot.values.diagnostics_ring_capacity));
    }

    const auto ini_path = spec.paths.ini_relative_path.empty()
        ? context->runtime_root / L"config" / ABC_BRAND_CONFIG_INI_W
        : (spec.paths.ini_relative_path.is_absolute()
            ? spec.paths.ini_relative_path
            : context->runtime_root / spec.paths.ini_relative_path);
    context->config = AnalyzerConfig::Load(ini_path);
    for (const auto& diagnostic : context->config.diagnostics) {
        context->Log(LogLevel::Warning, "config.invalid_value",
            "config_key=" + diagnostic.key + " reason=" + diagnostic.message);
    }
    if (context->config.game_id.empty()) {
        context->config.game_id = spec.default_game_id;
    }
    if (context->config.pipe_prefix.empty() && !spec.resolve_pipe_name) {
        context->config.pipe_prefix = !spec.default_pipe_prefix.empty()
            ? spec.default_pipe_prefix : WideAscii(ABC_BRAND_PASCAL);
    }
    if (spec.adjust_config) {
        spec.adjust_config(*context);
    }

    const auto preferred_language = (spec.prefer_settings_language && settings_snapshot.ready)
        ? settings_snapshot.values.interface_language
        : context->config.platform_language;
    const auto locale = ResolveUserLocale(preferred_language);
    if (locale.system_query_failed) {
        context->Log(LogLevel::Warning, "i18n.system_locale_unavailable",
            "requested_locale=auto fallback_locale=en-US");
    }
    auto catalog = LoadHostCatalog(locale.locale, context->runtime_root / L"locales" / L"host");
    for (const auto& diagnostic : catalog.diagnostics) {
        context->Log(LogLevel::Warning, "i18n.host_catalog_invalid",
            "catalog_path=" + diagnostic.path + " reason=" + diagnostic.message);
    }
    context->translator = std::move(catalog.translator);

    if (spec.enable_telemetry && context->config.telemetry_enabled) {
        try {
            TelemetryOptions telemetry_options;
            if (!context->config.telemetry_endpoint.empty()) {
                telemetry_options.endpoint = context->config.telemetry_endpoint;
            }
            telemetry_options.language = LocaleName(context->translator->locale());
            if (context->bootstrap_type == abi::kBootstrapTypeDwmapiProxy) {
                telemetry_options.mode = "proxy";
            } else if (context->bootstrap_type == abi::kBootstrapTypeExternal) {
                telemetry_options.mode = "inject";
            }
            if (!telemetry_options.endpoint.empty()) {
                context->telemetry = std::make_shared<TelemetryClient>(std::move(telemetry_options));
            }
        } catch (...) {
            // Optional telemetry must never fail runtime startup.
        }
    }

    context->profile_diagnostics = "null";
    if (spec.write_diagnostics_summary) {
        spec.write_diagnostics_summary(*context, "starting");
    }
    if (spec.on_runtime_started) {
        spec.on_runtime_started(*context);
    } else {
        context->Log(LogLevel::Info, "runtime.start",
            "runtime=start version=" + std::string(abi::kSDK_VERSION_STRING));
    }
    return stop_token.stop_requested() ? ERROR_CANCELLED : ERROR_SUCCESS;
}

DWORD StopPluginHost(
    const std::shared_ptr<CoreHostContext>& context,
    const std::shared_ptr<CoreHostSpec>& spec,
    std::chrono::milliseconds timeout) noexcept {
    const auto current = context->PluginHostSnapshot();
    if (current != nullptr && spec->is_platform_quarantined &&
        spec->is_platform_quarantined(current.get())) {
        context->Log(LogLevel::Warning, "plugin.host.stop_deferred",
            "plugin_host=stop_deferred reason=platform_ui_quarantine");
        return ERROR_TIMEOUT;
    }
    const auto plugins = context->TakePluginHost();
    if (plugins == nullptr) {
        return ERROR_SUCCESS;
    }
    bool stopped{};
    try {
        stopped = plugins->StopForRuntime(timeout);
        const auto diagnostics = plugins->StopDiagnostics();
        std::ostringstream json;
        json << '[';
        for (std::size_t index = 0; index < diagnostics.size(); ++index) {
            if (index != 0) json << ',';
            const auto& d = diagnostics[index];
            json << "{\"id\":\"" << EscapeJson(d.id)
                 << "\",\"generation\":" << d.generation
                 << ",\"drained\":" << (d.drained ? "true" : "false")
                 << ",\"timedOut\":" << (d.timed_out ? "true" : "false")
                 << ",\"inFlight\":" << d.in_flight_callbacks
                 << ",\"resources\":" << d.resources
                 << ",\"reason\":\"" << EscapeJson(d.reason) << "\"}";
        }
        json << ']';
        context->plugin_stop_diagnostics = json.str();
        context->Log(stopped ? LogLevel::Info : LogLevel::Warning, "plugin.host.stopped",
            "plugin_host=stopped drained=" + std::to_string(stopped ? 1 : 0) +
                " generations=" + std::to_string(diagnostics.size()));
    } catch (...) {
        context->plugin_stop_diagnostics = "[]";
        context->Log(LogLevel::Error, "plugin.host.stop_failed", "plugin_host=stop_exception");
        return CurrentExceptionError();
    }
    return stopped ? ERROR_SUCCESS : ERROR_TIMEOUT;
}

PlatformDiagnostics BuildBasePlatformDiagnostics(
    const std::shared_ptr<CoreHostContext>& context,
    const std::shared_ptr<CoreHostSpec>& spec) {
    PlatformDiagnostics diagnostics;
    diagnostics.hook_manager = context->hooks;
    diagnostics.translator = context->translator;
    diagnostics.runtime_version = abi::kSDK_VERSION_STRING;
    diagnostics.runtime_root = context->runtime_root;
    diagnostics.log_file = context->runtime_root / context->platform_log_name_;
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
            : RepositoryOperationSubmission{false, 0, "repository coordinator is unavailable"};
    };
    diagnostics.repository_install = [context](std::string_view id, std::string_view version) {
        return context->repository != nullptr
            ? context->repository->InstallPlugin(id, version)
            : RepositoryOperationSubmission{false, 0, "repository coordinator is unavailable"};
    };
    diagnostics.repository_uninstall = [context](std::string_view id) {
        return context->repository != nullptr
            ? context->repository->UninstallPlugin(id)
            : RepositoryOperationSubmission{false, 0, "repository coordinator is unavailable"};
    };
    diagnostics.repository_config = [context] {
        return context->repository != nullptr
            ? context->repository->Configuration()
            : PluginRepositoryConfig{};
    };
    diagnostics.repository_configure = [context](const PluginRepositoryConfig& config) {
        return context->repository != nullptr
            ? context->repository->Configure(config)
            : RepositoryOperationSubmission{false, 0, "repository coordinator is unavailable"};
    };
    diagnostics.settings_snapshot = [context] {
        return context->settings != nullptr
            ? context->settings->Snapshot()
            : PlatformSettingsSnapshot{};
    };
    diagnostics.settings_apply = [context](const PlatformSettingsApplyRequest& request) {
        if (context->settings == nullptr) return PlatformSettingsApplyResult{};
        const auto previous = context->settings->Snapshot().values;
        auto result = context->settings->Apply(request);
        if (!result.Applied()) return result;
        const auto& values = result.snapshot.values;
        if (previous.diagnostics_log_level != values.diagnostics_log_level ||
            previous.diagnostics_ring_capacity != values.diagnostics_ring_capacity) {
            std::shared_ptr<StructuredLogger> active_logger;
            {
                std::scoped_lock lock(context->log_mutex);
                active_logger = context->logger;
            }
            if (active_logger != nullptr) {
                const auto level = MapMinimumLogLevel(values.diagnostics_log_level);
                const auto capacity = values.diagnostics_ring_capacity;
                const bool applied = active_logger->Reconfigure(level, capacity);
                LogDetails details;
                details.event_id = applied ? "logging.configured" : "logging.reconfigure_failed";
                details.fields = {{"minimum_level", std::string(LogLevelName(level))},
                                  {"ring_capacity", std::to_string(capacity)}};
                static_cast<void>(active_logger->Log(
                    applied ? LogLevel::Info : LogLevel::Error, "runtime",
                    applied ? "Log settings applied" : "Failed to apply log settings",
                    std::move(details)));
            }
        }
        if (context->repository != nullptr) {
            static_cast<void>(context->repository->Refresh());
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
    diagnostics.game_pump = [weak = context->session]() -> std::size_t {
        const auto session = weak.lock();
        return session == nullptr ? 0 : session->Dispatchers().PumpGame();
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
    const auto& names = spec->service_names;
    const std::string websocket_id = names.websocket.empty()
        ? std::string(abi::kWEBSOCKET_SERVICE_V1_ID) : names.websocket;
    const std::string web_id = names.web.empty()
        ? std::string(kWebServerServiceId) : names.web;

    if (spec->separate_logger_service) {
        RegisterServiceOrThrow(*graph, {
            .id = names.logger,
            .version = 1,
            .startup = ServiceStartup::Blocking,
            .affinity = ServiceAffinity::Lifecycle,
            .start = [context, spec](std::stop_token) -> DWORD {
                std::error_code error;
                std::filesystem::create_directories(context->log_directory, error);
                std::filesystem::create_directories(context->runtime_root / L"state", error);
                StartLoggerAndCrashReporter(context, *spec);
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
        }, "register logger service");
    }

    std::vector<ServiceDependency> config_deps;
    if (spec->separate_logger_service) {
        config_deps.push_back({names.logger, 1});
    }
    RegisterServiceOrThrow(*graph, {
        .id = names.config,
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Lifecycle,
        .required_dependencies = std::move(config_deps),
        .start = [context, spec](std::stop_token stop_token) -> DWORD {
            return InitializeCoreConfigAndServices(context, *spec, stop_token);
        },
        .stop = [context]() {
            context->settings.reset();
        },
    }, "register config service");

    const std::vector<ServiceDependency> web_deps = !spec->web_dependencies.empty()
        ? spec->web_dependencies
        : std::vector<ServiceDependency>{{names.config, 1}};

    RegisterServiceOrThrow(*graph, {
        .id = websocket_id,
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Lifecycle,
        .required_dependencies = web_deps,
        .start = [context, spec](std::stop_token stop_token) -> DWORD {
            if (stop_token.stop_requested()) return ERROR_CANCELLED;
            auto server = spec->websocket_port != 0
                ? std::make_shared<WebSocketServer>(spec->websocket_port)
                : std::make_shared<WebSocketServer>();
            if (!server->Start()) {
                context->Log(LogLevel::Warning, "websocket.unavailable",
                    "websocket=unavailable reason=listen-failed");
                return ERROR_SUCCESS;
            }
            const auto* service = server->Service();
            if (service == nullptr || !ProcessAdapterServices().Publish(
                    abi::kWEBSOCKET_SERVICE_V1_ID,
                    abi::kWEBSOCKET_SERVICE_V1_VERSION,
                    service, {}, std::static_pointer_cast<const void>(server))) {
                server->Stop();
                context->Log(LogLevel::Warning, "websocket.unavailable",
                    "websocket=unavailable reason=service-publish-failed");
                return ERROR_SUCCESS;
            }
            context->websocket = std::move(server);
            context->Log(LogLevel::Info, "websocket.ready",
                "websocket=ready address=127.0.0.1:" +
                    std::to_string(context->websocket->Snapshot().port));
            if (stop_token.stop_requested()) {
                static_cast<void>(ProcessAdapterServices().Revoke(
                    abi::kWEBSOCKET_SERVICE_V1_ID, context->websocket->Service()));
                context->websocket->Stop();
                context->websocket.reset();
                return ERROR_CANCELLED;
            }
            return ERROR_SUCCESS;
        },
        .stop = [context]() {
            if (auto server = std::exchange(context->websocket, {})) {
                static_cast<void>(ProcessAdapterServices().Revoke(
                    abi::kWEBSOCKET_SERVICE_V1_ID, server->Service()));
                server->Stop();
            }
        },
    }, "register websocket service");

    RegisterServiceOrThrow(*graph, {
        .id = web_id,
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Lifecycle,
        .required_dependencies = web_deps,
        .start = [context](std::stop_token stop_token) -> DWORD {
            if (stop_token.stop_requested()) return ERROR_CANCELLED;
            auto server = std::make_shared<WebServer>(
                [session = context->session](
                    std::string owner, std::uint64_t generation, std::function<void()> work) {
                    const auto runtime = session.lock();
                    return runtime != nullptr && static_cast<bool>(runtime->Dispatchers().Post(
                        ExecutionDomain::Worker,
                        std::string(abi::kWEB_SERVICE_V1_ID) + "." + owner,
                        generation, std::move(work)));
                });
            if (!server->Start()) {
                const DWORD error = server->LastError() != ERROR_SUCCESS
                    ? server->LastError() : ERROR_OPEN_FAILED;
                context->Log(LogLevel::Warning, "web.unavailable",
                    "web=unavailable reason=listen-failed error=" + std::to_string(error));
                return ERROR_SUCCESS;
            }
            if (!ProcessAdapterServices().Publish(
                    kWebProviderId, 1, server->Provider(), {},
                    std::static_pointer_cast<const void>(server))) {
                server->Stop();
                context->Log(LogLevel::Warning, "web.unavailable",
                    "web=unavailable reason=provider-publish-failed");
                return ERROR_SUCCESS;
            }
            context->web = std::move(server);
            context->Log(LogLevel::Info, "web.ready", "web=ready");
            if (stop_token.stop_requested()) {
                static_cast<void>(ProcessAdapterServices().Revoke(
                    kWebProviderId, context->web->Provider()));
                context->web->Stop();
                context->web.reset();
                return ERROR_CANCELLED;
            }
            return ERROR_SUCCESS;
        },
        .stop = [context]() {
            if (auto server = std::exchange(context->web, {})) {
                static_cast<void>(ProcessAdapterServices().Revoke(
                    kWebProviderId, server->Provider()));
                server->Stop();
            }
        },
    }, "register web service");

    const std::vector<ServiceDependency> repo_deps = !spec->repository_dependencies.empty()
        ? spec->repository_dependencies
        : std::vector<ServiceDependency>{{names.config, 1}};
    RegisterServiceOrThrow(*graph, {
        .id = names.repository,
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Worker,
        .required_dependencies = repo_deps,
        .start = [context](std::stop_token stop_token) -> DWORD {
            if (stop_token.stop_requested()) return ERROR_CANCELLED;
            RepositoryCoordinatorOptions options;
            options.runtime_root = context->runtime_root;
            options.configuration_file = context->runtime_root / L"config" / L"plugin-repositories.json";
            options.plugin_directory = context->config.plugin_directory.is_absolute()
                ? context->config.plugin_directory
                : context->runtime_root / context->config.plugin_directory;
            options.game = context->config.game_id;
            options.api_major = abi::kPLUGIN_API_V1_MAJOR;
            if (context->settings != nullptr) {
                const auto settings = context->settings->Snapshot();
                if (settings.ready) options.automatic_refresh = settings.values.updates_automatic_check;
            }
            auto repository = std::make_shared<RepositoryCoordinator>(std::move(options));
            const bool started = repository->Start();
            const auto snapshot = repository->Snapshot();
            context->repository_diagnostics = SerializeRepositoryCoordinatorSnapshotJson(snapshot);
            context->Log(started ? LogLevel::Info : LogLevel::Warning,
                "repository.coordinator",
                "repository=" + std::string(RepositoryCoordinatorStateName(snapshot.state)) +
                    " sources=" + std::to_string(snapshot.configured_sources) +
                    " plugins=" + std::to_string(snapshot.plugins.size()) +
                    " reason=" + snapshot.reason,
                LogThreadDomain::Worker);
            if (!started) return ERROR_GEN_FAILURE;
            if (stop_token.stop_requested()) {
                repository->Stop();
                return ERROR_CANCELLED;
            }
            context->repository = std::move(repository);
            return ERROR_SUCCESS;
        },
        .stop = [context]() {
            if (auto repository = std::exchange(context->repository, {})) {
                context->repository_diagnostics =
                    SerializeRepositoryCoordinatorSnapshotJson(repository->Snapshot());
                repository->Stop();
            }
        },
    }, "register repository coordinator service");

    if (spec->register_services) {
        spec->register_services(*graph, context);
    }

    std::vector<ServiceDependency> plugin_deps;
    std::vector<ServiceDependency> plugin_opt_deps;
    if (!spec->plugin_dependencies.empty()) {
        plugin_deps = spec->plugin_dependencies;
        plugin_opt_deps.push_back({web_id, 1});
    } else {
        plugin_deps.push_back({names.config, 1});
        plugin_deps.push_back({websocket_id, 1});
        plugin_opt_deps.push_back({web_id, 1});
        if (!spec->engine_service_id.empty()) {
            plugin_deps.push_back({spec->engine_service_id, 1});
        }
    }

    RegisterServiceOrThrow(*graph, {
        .id = names.plugins,
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Lifecycle,
        .required_dependencies = std::move(plugin_deps),
        .optional_dependencies = std::move(plugin_opt_deps),
        .start = [context, spec](std::stop_token stop_token) -> DWORD {
            if (stop_token.stop_requested()) return ERROR_CANCELLED;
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
            auto lifecycle_dispatcher = [session = context->session](
                std::string owner, std::uint64_t generation, std::function<void()> callback) -> bool {
                const auto runtime = session.lock();
                if (runtime == nullptr || !callback) return false;
                return static_cast<bool>(runtime->Dispatchers().Post(
                    ExecutionDomain::Lifecycle, std::move(owner), generation, std::move(callback)));
            };
            auto worker_dispatcher = [session = context->session](
                std::string owner, std::uint64_t generation, std::function<void()> task) -> bool {
                const auto runtime = session.lock();
                if (runtime == nullptr || !task) return false;
                return static_cast<bool>(runtime->Dispatchers().Post(
                    ExecutionDomain::Worker, std::move(owner), generation, std::move(task)));
            };
            auto ipc_post = [session = context->session](
                std::uint32_t affinity,
                std::string owner, std::uint64_t generation, std::function<void()> callback) -> bool {
                const auto runtime = session.lock();
                if (runtime == nullptr || !callback) return false;
                ExecutionDomain domain = ExecutionDomain::Worker;
                switch (affinity) {
                case abi::kIPC_AFFINITY_V1_LIFECYCLE: domain = ExecutionDomain::Lifecycle; break;
                case abi::kIPC_AFFINITY_V1_GAME: domain = ExecutionDomain::Game; break;
                case abi::kIPC_AFFINITY_V1_RENDER: domain = ExecutionDomain::Render; break;
                default: domain = ExecutionDomain::Worker; break;
                }
                return static_cast<bool>(runtime->Dispatchers().Post(
                    domain, std::move(owner), generation, std::move(callback)));
            };

            std::shared_ptr<PluginManager> plugins;
            if (spec->create_plugin_manager) {
                plugins = spec->create_plugin_manager(
                    *context, plugin_dir, budgets,
                    std::move(lifecycle_dispatcher), std::move(worker_dispatcher),
                    std::move(ipc_post), std::move(host_options));
            } else {
                plugins = std::make_shared<PluginManager>(
                    context->runtime_root, plugin_dir, context->memory_services, budgets,
                    context->logger, std::move(lifecycle_dispatcher), std::move(worker_dispatcher),
                    std::move(ipc_post), std::unique_ptr<HookBackend>{}, context->hooks,
                    std::move(host_options), &CreatePluginUiServices);
            }
            plugins->SetTranslator(context->translator);
            if (context->telemetry != nullptr) {
                plugins->SetUsageObserver(
                    [session = context->session, telemetry = context->telemetry](
                        std::vector<PluginUsageObservation> observations) {
                        if (const auto runtime = session.lock()) {
                            static_cast<void>(runtime->Dispatchers().Post(
                                ExecutionDomain::Worker, "runtime.telemetry", 1,
                                [telemetry, observations = std::move(observations)] {
                                    for (const auto& observation : observations) {
                                        telemetry->ObservePlugins({observation.id}, observation.observed_at);
                                    }
                                }));
                        }
                    });
            }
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
        .stop = [context, spec]() {
            const DWORD stopped = StopPluginHost(context, spec, spec->plugin_stop_timeout);
            if (stopped != ERROR_SUCCESS) {
                throw std::system_error(static_cast<int>(stopped), std::system_category());
            }
        },
    }, "register plugin host service");

    const std::vector<ServiceDependency> pipe_deps = !spec->pipe_dependencies.empty()
        ? spec->pipe_dependencies
        : std::vector<ServiceDependency>{{names.plugins, 1}};
    const std::weak_ptr<ServiceGraph> weak_services = graph;
    RegisterServiceOrThrow(*graph, {
        .id = names.pipe,
        .version = 1,
        .startup = ServiceStartup::Blocking,
        .affinity = ServiceAffinity::Worker,
        .required_dependencies = pipe_deps,
        .start = [context, spec, weak_services](std::stop_token stop_token) -> DWORD {
            if (stop_token.stop_requested()) return ERROR_CANCELLED;
            AnalyzerOptions analyzer_options;
            if (spec->build_runtime_status) {
                analyzer_options.runtime_status = [context, spec, weak_services] {
                    return spec->build_runtime_status(context, weak_services);
                };
            } else {
                analyzer_options.runtime_status = [context, spec] {
                    return BuildDefaultRuntimeStatusJson(context, spec);
                };
            }
            analyzer_options.memory_services = context->memory_services;
            if (spec->configure_analyzer) {
                spec->configure_analyzer(analyzer_options, *context);
            }
            auto analyzer = std::make_shared<const Analyzer>(
                context->runtime_root, context->config, std::move(analyzer_options));
            const std::wstring pipe_name = spec->resolve_pipe_name
                ? spec->resolve_pipe_name(*context)
                : (L"\\\\.\\pipe\\LOCAL\\" + context->config.pipe_prefix + L"-" +
                    std::to_wstring(GetCurrentProcessId()));
            auto pipe = std::make_shared<DiagnosticPipeService>(
                PipeServiceOptions{std::move(analyzer), pipe_name});
            const DWORD prepared = pipe->Prepare();
            if (prepared != ERROR_SUCCESS) {
                context->Log(LogLevel::Error, "diagnostics.pipe_prepare_failed",
                    "pipe_prepare=failed code=" + std::to_string(prepared));
                return ERROR_SUCCESS;
            }
            if (stop_token.stop_requested()) {
                pipe->Stop();
                return ERROR_CANCELLED;
            }
            std::string pipe_message = "pipe=" + PathToUtf8(std::filesystem::path(pipe_name));
            context->Log(LogLevel::Info, "diagnostics.pipe_ready", std::move(pipe_message));
            {
                std::scoped_lock lock(context->log_mutex);
                context->diagnostic_pipe = std::move(pipe);
            }
            return ERROR_SUCCESS;
        },
        .stop = [context]() {
            std::shared_ptr<DiagnosticPipeService> pipe;
            {
                std::scoped_lock lock(context->log_mutex);
                pipe = std::move(context->diagnostic_pipe);
            }
            if (pipe != nullptr) {
                pipe->Stop();
            }
        },
    }, "register diagnostic pipe service");

    return graph;
}

void ShutdownHost(
    const std::shared_ptr<CoreHostContext>& context,
    const std::shared_ptr<CoreHostSpec>& spec) noexcept {
    if (spec->on_shutdown) {
        try { spec->on_shutdown(*context); } catch (...) {}
    }
    try {
        if (context->crash_reporter != nullptr) context->crash_reporter->Uninstall();
        context->crash_reporter.reset();
    } catch (...) {
    }
    try {
        if (spec->write_diagnostics_summary) {
            spec->write_diagnostics_summary(*context, "stopped");
        }
        context->Log(LogLevel::Info, "runtime.stop", "runtime=stopped");
    } catch (...) {
    }
    std::shared_ptr<StructuredLogger> active_logger;
    {
        std::scoped_lock lock(context->log_mutex);
        active_logger = std::move(context->logger);
    }
    if (active_logger != nullptr) {
        try {
            const bool stopped = active_logger->Stop();
            const auto stats = active_logger->Stats();
            if (!stopped || stats.error_count != 0 || stats.dropped != 0) {
                std::scoped_lock lock(context->log_mutex);
                std::ofstream output(
                    context->log_directory / context->runtime_log_name_, std::ios::app);
                output << "pid=" << GetCurrentProcessId()
                       << " structured_logger=degraded stopped=" << (stopped ? 1 : 0)
                       << " errors=" << stats.error_count
                       << " dropped=" << stats.dropped;
                if (const auto failure = active_logger->LastError()) {
                    output << " operation=" << static_cast<unsigned>(failure->operation)
                           << " code=" << failure->code.value();
                }
                output << '\n';
            }
        } catch (...) {
            try {
                std::scoped_lock lock(context->log_mutex);
                std::ofstream(
                    context->log_directory / context->runtime_log_name_, std::ios::app)
                    << "pid=" << GetCurrentProcessId()
                    << " structured_logger=stop_exception\n";
            } catch (...) {
            }
        }
    }
}

}  // namespace

DWORD ValidateCoreStartRequest(
    const CoreStartRequest& request,
    std::uint32_t expected_struct_size,
    std::uint32_t actual_struct_size,
    std::uint32_t expected_abi_version,
    std::uint32_t max_bootstrap_type,
    std::uint32_t allowed_flags) noexcept {
    if (actual_struct_size < expected_struct_size) return ERROR_INSUFFICIENT_BUFFER;
    if (request.bootstrap_abi_version != expected_abi_version) return ERROR_REVISION_MISMATCH;
    if ((request.flags & ~allowed_flags) != 0) return ERROR_INVALID_FLAGS;
    if (request.bootstrap_type > max_bootstrap_type) return ERROR_INVALID_PARAMETER;
    return ERROR_SUCCESS;
}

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

std::wstring CoreHostContext::RuntimeLogPath() const {
    return (log_directory / runtime_log_name_).wstring();
}

std::wstring CoreHostContext::RuntimeJsonlPath() const {
    return (log_directory / runtime_jsonl_name_).wstring();
}

std::wstring CoreHostContext::PlatformLogPath() const {
    return (runtime_root / platform_log_name_).wstring();
}

void CoreHostContext::Log(
    LogLevel level,
    std::string event_id,
    std::string message,
    LogThreadDomain domain) const noexcept {
    try {
        std::shared_ptr<StructuredLogger> active_logger;
        {
            std::scoped_lock lock(log_mutex);
            std::ofstream(log_directory / runtime_log_name_, std::ios::app)
                << "pid=" << GetCurrentProcessId() << ' ' << message << '\n';
            active_logger = logger;
        }
        if (active_logger == nullptr) return;
        LogDetails details;
        details.thread_domain = domain;
        details.event_id = std::move(event_id);
        static_cast<void>(active_logger->Log(level, "runtime", std::move(message), std::move(details)));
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

void CoreHostApp::ArchiveStoppedSessionLocked() {
    if (session_ == nullptr ||
        session_->Snapshot().state != abi::kRuntimeStateStopped) {
        return;
    }
    session_->Join();
    last_snapshot_ = session_->Snapshot();
    session_.reset();
}

DWORD CoreHostApp::Start(const CoreStartRequest& request, CoreHostSpec spec) noexcept {
    bool committed = false;
    bool claimed = false;
    try {
        {
            std::scoped_lock lock(mutex_);
            ArchiveStoppedSessionLocked();
            if (session_ != nullptr || starting_) {
                return ERROR_ALREADY_INITIALIZED;
            }
            const DWORD claim_error = process_claim_.Acquire();
            if (claim_error != ERROR_SUCCESS) {
                return claim_error;
            }
            starting_ = true;
            claimed = true;
        }
        struct StartCleanup final {
            CoreHostApp* self;
            bool& committed;
            bool& claimed;
            ~StartCleanup() {
                if (committed || !claimed) return;
                std::scoped_lock lock(self->mutex_);
                self->starting_ = false;
                self->process_claim_.Release();
            }
        } cleanup{this, committed, claimed};

        auto shared_spec = std::make_shared<CoreHostSpec>(std::move(spec));
        const auto start_context = NormalizeStartContext(request, *shared_spec);

        if (shared_spec->before_session_start) {
            const DWORD pre_error = shared_spec->before_session_start(
                request, start_context.runtime_root, process_hooks_);
            if (pre_error != ERROR_SUCCESS) {
                return pre_error;
            }
        }

        const std::wstring lower_brand = LowerBrandW();
        auto context = std::make_shared<CoreHostContext>();
        context->runtime_root = start_context.runtime_root;
        context->log_directory = start_context.log_directory;
        context->core_module = request.core_module != nullptr
            ? request.core_module : reinterpret_cast<HMODULE>(&__ImageBase);
        context->game_module = start_context.game_module;
        context->start_flags = request.flags;
        context->bootstrap_type = request.bootstrap_type;
        context->memory_services = CreateCoreMemoryServices();
        context->hooks = process_hooks_;
        context->runtime_log_name_ = !shared_spec->paths.runtime_log_name.empty()
            ? shared_spec->paths.runtime_log_name : (lower_brand + L"-runtime.log");
        context->runtime_jsonl_name_ = !shared_spec->paths.runtime_jsonl_name.empty()
            ? shared_spec->paths.runtime_jsonl_name : (lower_brand + L"-runtime.jsonl");
        context->platform_log_name_ = !shared_spec->paths.platform_log_name.empty()
            ? shared_spec->paths.platform_log_name : (lower_brand + L"-platform.log");

        auto services = BuildServiceGraph(context, shared_spec);

        RuntimeSessionOptions options;
        options.services = std::move(services);
        options.stop_plugins = [context, shared_spec](std::chrono::milliseconds timeout) -> DWORD {
            return StopPluginHost(context, shared_spec, timeout);
        };
        options.shutdown = [context, shared_spec] {
            ShutdownHost(context, shared_spec);
        };

        options.workers.push_back({
            "pipe",
            [context](std::stop_token stop_token) -> DWORD {
                std::shared_ptr<DiagnosticPipeService> pipe;
                {
                    std::scoped_lock lock(context->log_mutex);
                    pipe = context->diagnostic_pipe;
                }
                if (pipe == nullptr) return ERROR_SUCCESS;
                const DWORD result = pipe->Run(stop_token);
                if (result != ERROR_SUCCESS && !stop_token.stop_requested()) {
                    context->Log(LogLevel::Error, "diagnostics.pipe_run_failed",
                        "pipe_run=failed code=" + std::to_string(result),
                        LogThreadDomain::Worker);
                    return ERROR_SUCCESS;
                }
                return result;
            },
        });

        if (shared_spec->run_platform) {
            options.workers.push_back({
                "platform",
                [context, shared_spec](std::stop_token stop_token) -> DWORD {
                    if (stop_token.stop_requested() || !context->config.platform_enabled) {
                        return ERROR_SUCCESS;
                    }
                    const auto plugins = context->PluginHostSnapshot();
                    if (plugins == nullptr) return ERROR_SUCCESS;
                    auto diagnostics = BuildBasePlatformDiagnostics(context, shared_spec);
                    const DWORD rc = shared_spec->run_platform(
                        *context, std::move(diagnostics), plugins, stop_token);
                    if (rc != ERROR_SUCCESS) return rc;
                    if (shared_spec->is_platform_quarantined &&
                        shared_spec->is_platform_quarantined(context->PluginHostSnapshot().get())) {
                        return ERROR_TIMEOUT;
                    }
                    return ERROR_SUCCESS;
                },
            });
        }

        if (shared_spec->enable_runtime_health_worker) {
            options.workers.push_back({
                "runtime-health",
                [context](std::stop_token stop_token) -> DWORD {
                    constexpr auto kStabilityWindow = std::chrono::seconds(5);
                    std::condition_variable_any timer;
                    std::mutex wait_mutex;
                    {
                        std::unique_lock wait_lock(wait_mutex);
                        timer.wait_for(wait_lock, stop_token, kStabilityWindow,
                            [] { return false; });
                    }
                    if (stop_token.stop_requested()) return ERROR_SUCCESS;
                    const auto session = context->session.lock();
                    if (session == nullptr ||
                        session->Snapshot().state != abi::kRuntimeStateRunning) {
                        return ERROR_SUCCESS;
                    }
                    context->Log(LogLevel::Info, "runtime.health_confirmed",
                        "runtime_health=confirmed version=" + std::string(abi::kSDK_VERSION_STRING),
                        LogThreadDomain::Worker);
                    return ERROR_SUCCESS;
                },
            });
        }

        if (shared_spec->enable_telemetry) {
            options.workers.push_back({
                "telemetry",
                [context](std::stop_token stop_token) -> DWORD {
                    if (context->telemetry != nullptr) {
                        context->telemetry->Run(stop_token);
                    }
                    return ERROR_SUCCESS;
                },
            });
        }

        if (shared_spec->enable_plugin_cache_sweeper) {
            options.workers.push_back({
                "plugin-cache",
                [context](std::stop_token stop_token) -> DWORD {
                    const auto& configured = context->config.plugin_directory;
                    const auto directory = configured.is_absolute()
                        ? configured : context->runtime_root / configured;
                    std::condition_variable_any timer;
                    std::mutex wait_mutex;
                    while (!stop_token.stop_requested()) {
                        const auto began = GetTickCount64();
                        std::shared_ptr<StructuredLogger> active_logger;
                        {
                            std::scoped_lock lock(context->log_mutex);
                            active_logger = context->logger;
                        }
                        const auto result = ReclaimStalePluginCaches(
                            directory / L".cache", stop_token, active_logger);
                        if (stop_token.stop_requested()) break;
                        context->Log(LogLevel::Info, "plugin.cache.sweep",
                            "reclaimed=" + std::to_string(result.reclaimed) +
                                " in_use=" + std::to_string(result.in_use) +
                                " failed=" + std::to_string(result.failed) +
                                " elapsed_ms=" + std::to_string(GetTickCount64() - began),
                            LogThreadDomain::Worker);
                        std::unique_lock wait_lock(wait_mutex);
                        timer.wait_for(wait_lock, stop_token, std::chrono::minutes(1),
                            [] { return false; });
                    }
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
        {
            std::scoped_lock lock(mutex_);
            starting_ = false;
            session_ = session;
            if (started != ERROR_SUCCESS) {
                ArchiveStoppedSessionLocked();
                process_claim_.Release();
            }
            committed = true;
        }
        return started;
    } catch (...) {
        return CurrentExceptionError();
    }
}

DWORD CoreHostApp::RequestStop() noexcept {
    try {
        std::shared_ptr<RuntimeSession> session;
        {
            std::scoped_lock lock(mutex_);
            session = session_;
            if (session == nullptr &&
                last_snapshot_.state == abi::kRuntimeStateStopped) {
                return ERROR_SUCCESS;
            }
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
            if (session == nullptr) {
                return last_snapshot_.state == abi::kRuntimeStateStopped
                    ? ERROR_SUCCESS : ERROR_NOT_READY;
            }
        }
        const auto timeout = timeout_ms == INFINITE
            ? std::chrono::milliseconds::max()
            : std::chrono::milliseconds(timeout_ms);
        if (!session->WaitForStop(timeout)) {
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
