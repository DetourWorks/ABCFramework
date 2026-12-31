#include "test_harness.hpp"

#include <abc/hook_manager.hpp>
#include <abc/ue/platform_host_page_provider.hpp>
#include <abc/ue/profile_runtime.hpp>
#include <abc/ue/tick_adapter.hpp>

#include <memory>
#include <string>

namespace {
using namespace abc;
using namespace abc::ue;
using namespace abc_test;

ABC_TEST(ue_shared_profile_runtime_missing_profiles_reports_diagnostics) {
    Sandbox box("abc-ue-shared");
    UeProfileRuntimeOptions opts;
    opts.game_id = "synth-ue-game";
    opts.default_module_name = L"nonexistent-synth-module.exe";
    opts.runtime_root = box.root;
    opts.hooks = std::make_shared<HookManager>(CreateMinHookBackend());
    opts.required_features = {"game_tick"};

    auto runtime = std::make_shared<UeProfileRuntime>(std::move(opts));
    REQUIRE(!runtime->Refresh());
    const auto snap = runtime->Snapshot();
    REQUIRE(!snap.profile.has_value());
    const std::string diag = runtime->DiagnosticsJson();
    REQUIRE(!diag.empty());
    REQUIRE(diag.find("{") == 0);

    const auto compat = runtime->CompatibilitySnapshot();
    REQUIRE(compat.level == CompatibilityLevel::CoreOnly || compat.level == CompatibilityLevel::Unknown);
    REQUIRE(!compat.reason.empty());

    const std::string rq = runtime->ExecuteReflectionQuery("{}");
    REQUIRE(!rq.empty());
}

ABC_TEST(ue_shared_tick_adapter_without_profile_stops_cleanly) {
    Sandbox box("abc-ue-tick");
    auto hooks = std::make_shared<HookManager>(CreateMinHookBackend());
    UeProfileRuntimeOptions opts;
    opts.game_id = "synth-ue-tick";
    opts.default_module_name = L"nonexistent-tick-module.exe";
    opts.runtime_root = box.root;
    opts.hooks = hooks;
    auto runtime = std::make_shared<UeProfileRuntime>(std::move(opts));

    UeTickAdapter adapter(runtime, hooks);
    adapter.SetTickCallback([](double) {});
    REQUIRE(!adapter.Start());
    REQUIRE(!adapter.Started());
    REQUIRE(adapter.ClearTickCallback());
    REQUIRE(adapter.Stop());
    REQUIRE(adapter.HookSnapshot().empty());
}

ABC_TEST(ue_shared_compatibility_page_provider_overrides_and_snapshot) {
    Sandbox box("abc-ue-page");
    UeProfileRuntimeOptions opts;
    opts.game_id = "synth-ue-page";
    opts.default_module_name = L"nonexistent-page-module.exe";
    opts.runtime_root = box.root;
    auto runtime = std::make_shared<UeProfileRuntime>(std::move(opts));

    CompatibilityPageOptions page_opts;
    page_opts.labels.title_override = "UE Compatibility Test";
    page_opts.labels.developer_title_override = "UE Developer Test";
    page_opts.required_features = {"game_tick"};

    auto provider = CreateUeRuntimePageProvider(runtime, std::move(page_opts));
    REQUIRE(provider != nullptr);
    auto standalone = CreateUePlatformHostPageProvider({
        .labels = {
            .title_override = "Standalone UE Compat",
            .developer_title_override = "Standalone UE Dev",
        },
        .required_features = {"process_event"},
        .compatibility = [] { return EngineCompatibilitySnapshot{}; },
    });
    REQUIRE(standalone != nullptr);
}

}  // namespace

ABC_TEST_MAIN()
