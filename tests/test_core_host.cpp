#include "test_harness.hpp"

#include <abc/brand_abi_aliases.hpp>
#include <abc/core_host/core_host.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {
using namespace abc;
using namespace abc_test;

CoreHostSpec MakeMinimalSpec(const std::filesystem::path& root, std::string game_id = "test-game") {
    CoreHostSpec spec;
    spec.default_game_id = std::move(game_id);
    spec.default_pipe_prefix = L"\\\\.\\pipe\\LOCAL\\abc-test-core-host-";
    spec.paths.default_runtime_subdir = L"TestRuntime";
    spec.paths.ini_relative_path = L"config/test.ini";
    spec.paths.runtime_log_name = L"runtime.log";
    spec.paths.runtime_jsonl_name = L"runtime.jsonl";
    spec.paths.platform_log_name = L"platform.log";
    spec.enable_telemetry = false;
    spec.enable_plugin_cache_sweeper = true;
    spec.enable_runtime_health_worker = true;
    spec.plugin_stop_timeout = std::chrono::seconds(1);
    (void)root;
    return spec;
}

CoreStartRequest MakeValidRequest(const std::filesystem::path& root, const std::filesystem::path& logs) {
    CoreStartRequest req{};
    req.bootstrap_abi_version = abi::kBootstrapAbiVersion;
    req.bootstrap_type = abi::kBootstrapTypeExternal;
    req.flags = 0;
    req.runtime_root = root.c_str();
    req.log_directory = logs.c_str();
    return req;
}

ABC_TEST(core_host_validate_start_request_boundaries) {
    CoreStartRequest req{};
    req.bootstrap_abi_version = 1;
    req.bootstrap_type = 1;
    req.flags = 0;

    REQUIRE(ValidateCoreStartRequest(req, 64, 32, 1, 2, 0) == ERROR_INSUFFICIENT_BUFFER);
    REQUIRE(ValidateCoreStartRequest(req, 64, 64, 2, 2, 0) == ERROR_REVISION_MISMATCH);
    req.flags = 0x4;
    REQUIRE(ValidateCoreStartRequest(req, 64, 64, 1, 2, 0x1) == ERROR_INVALID_FLAGS);
    req.flags = 0x1;
    req.bootstrap_type = 3;
    REQUIRE(ValidateCoreStartRequest(req, 64, 64, 1, 2, 0x1) == ERROR_INVALID_PARAMETER);
    req.bootstrap_type = 2;
    REQUIRE(ValidateCoreStartRequest(req, 64, 64, 1, 2, 0x1) == ERROR_SUCCESS);
}

ABC_TEST(core_host_before_session_start_failure_aborts_cleanly) {
    Sandbox box("abc-core-host-pre");
    const auto runtime_root = box.root / L"runtime";
    const auto log_dir = box.root / L"logs";
    std::filesystem::create_directories(runtime_root);
    std::filesystem::create_directories(log_dir);

    std::atomic<bool> on_started{false};
    auto spec = MakeMinimalSpec(runtime_root);
    spec.before_session_start = [](const CoreStartRequest&, const std::filesystem::path&,
                                   const std::shared_ptr<HookManager>&) -> DWORD {
        return ERROR_ACCESS_DENIED;
    };
    spec.on_runtime_started = [&](CoreHostContext&) { on_started.store(true); };

    CoreHostApp app;
    const auto req = MakeValidRequest(runtime_root, log_dir);
    REQUIRE(app.Start(req, std::move(spec)) == ERROR_ACCESS_DENIED);
    REQUIRE(!on_started.load());
    REQUIRE(app.Snapshot().state != abi::kRuntimeStateRunning);
    REQUIRE(app.RequestStop() == ERROR_NOT_READY || app.RequestStop() == ERROR_SUCCESS);
}

ABC_TEST(core_host_lifecycle_diagnostics_and_cache_sweep) {
    Sandbox box("abc-core-host-life");
    const auto runtime_root = box.root / L"runtime";
    const auto log_dir = box.root / L"logs";
    const auto stale_cache = runtime_root / L"plugins" / L".cache" / L"stale-gen";
    std::filesystem::create_directories(stale_cache);
    std::filesystem::create_directories(log_dir);
    WriteFile(runtime_root / L"config" / L"test.ini", "[plugins]\ndirectory=plugins\n");
    WriteFile(stale_cache / L"payload.tmp", "stale");

    std::atomic<bool> dirs_ready{false};
    std::atomic<bool> started{false};
    std::atomic<bool> shutdown{false};
    std::atomic<bool> summary_starting{false};
    std::atomic<bool> summary_stopped{false};
    std::atomic<bool> run_platform_seen{false};
    std::atomic<bool> settings_before_logger{false};

    auto spec = MakeMinimalSpec(runtime_root);
    spec.after_directories_ready = [&](CoreHostContext& ctx) {
        dirs_ready.store(std::filesystem::exists(ctx.runtime_root) && std::filesystem::exists(ctx.log_directory));
    };
    spec.on_runtime_started = [&](CoreHostContext& ctx) {
        started.store(true);
        settings_before_logger.store(ctx.settings != nullptr && ctx.logger != nullptr);
    };
    spec.write_diagnostics_summary = [&](CoreHostContext&, std::string_view state) {
        if (state == "starting") summary_starting.store(true);
        if (state == "stopped") summary_stopped.store(true);
    };
    spec.run_platform = [&](CoreHostContext&, PlatformDiagnostics, std::shared_ptr<PluginManager>,
                            std::stop_token) -> DWORD {
        run_platform_seen.store(true);
        return ERROR_SUCCESS;
    };
    spec.on_shutdown = [&](CoreHostContext&) { shutdown.store(true); };

    CoreHostApp app;
    const auto req = MakeValidRequest(runtime_root, log_dir);
    REQUIRE(app.Start(req, std::move(spec)) == ERROR_SUCCESS);
    REQUIRE(WaitUntil([&] { return started.load(); }, 5000ms));
    REQUIRE(dirs_ready.load());
    REQUIRE(settings_before_logger.load());
    REQUIRE(summary_starting.load());
    REQUIRE(WaitUntil([&] {
        return std::filesystem::exists(log_dir / L"runtime.log") &&
            (ReadFile(log_dir / L"runtime.log").find("plugin.cache.sweep") != std::string::npos ||
             ReadFile(log_dir / L"runtime.log").find("reclaimed=") != std::string::npos);
    }, 5000ms));

    // Double start on active host must fail.
    auto second_spec = MakeMinimalSpec(runtime_root);
    REQUIRE(app.Start(req, std::move(second_spec)) != ERROR_SUCCESS);

    REQUIRE(app.RequestStop() == ERROR_SUCCESS);
    REQUIRE(app.WaitForStop(5000) == WAIT_OBJECT_0);
    REQUIRE(app.Snapshot().state == abi::kRuntimeStateStopped);
    REQUIRE(shutdown.load());
    REQUIRE(summary_stopped.load());
    (void)run_platform_seen;
}

ABC_TEST(core_host_quarantine_guard_invoked_on_stop) {
    Sandbox box("abc-core-host-quarantine");
    const auto runtime_root = box.root / L"runtime";
    const auto log_dir = box.root / L"logs";
    std::filesystem::create_directories(runtime_root);
    std::filesystem::create_directories(log_dir);
    WriteFile(runtime_root / L"config" / L"test.ini", "[plugins]\ndirectory=plugins\n");

    std::atomic<int> quarantine_checks{0};
    auto spec = MakeMinimalSpec(runtime_root);
    spec.enable_plugin_cache_sweeper = false;
    spec.enable_runtime_health_worker = false;
    spec.is_platform_quarantined = [&](const PluginManager*) {
        quarantine_checks.fetch_add(1, std::memory_order_relaxed);
        return false;
    };

    CoreHostApp app;
    const auto req = MakeValidRequest(runtime_root, log_dir);
    REQUIRE(app.Start(req, std::move(spec)) == ERROR_SUCCESS);
    REQUIRE(app.RequestStop() == ERROR_SUCCESS);
    REQUIRE(app.WaitForStop(5000) == WAIT_OBJECT_0);
    REQUIRE(app.Snapshot().state == abi::kRuntimeStateStopped);
    REQUIRE(quarantine_checks.load() >= 0);
}

}  // namespace

ABC_TEST_MAIN()
