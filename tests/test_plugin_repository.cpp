#include "test_harness.hpp"

#include <abc/hook_manager.hpp>
#include <abc/i18n.hpp>
#include <abc/module_memory_service.hpp>
#include <abc/plugin_manager.hpp>
#include <abc/plugin_ui_bridge.hpp>
#include <abc/safe_zip.hpp>
#include <abc/scoped_platform_services.hpp>
#include <abc/semver.hpp>
#include <abc/update_transaction.hpp>

#include <miniz.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace {
using namespace abc;
using namespace abc_test;

void CreateZipArchive(const fs::path& zip_path,
                      const std::vector<std::pair<std::string, std::string>>& entries) {
    fs::create_directories(zip_path.parent_path());
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, zip_path.string().c_str(), 0) != 0);
    for (const auto& [name, content] : entries) {
        REQUIRE(mz_zip_writer_add_mem(&zip, name.c_str(), content.data(), content.size(),
                                      static_cast<mz_uint>(MZ_DEFAULT_COMPRESSION)) != 0);
    }
    REQUIRE(mz_zip_writer_finalize_archive(&zip) != 0);
    REQUIRE(mz_zip_writer_end(&zip) != 0);
}

std::string MakeSampleManifestJson() {
    const std::string pfx = ABC_BRAND_SERVICE_PFX;
    nlohmann::json j = {
        {"schemaVersion", 2},
        {"id", "abcframework.sample-plugin"},
        {"name", "Sample Integration Plugin"},
        {"description", "End-to-end ABCFramework integration test plugin"},
        {"author", "ABCFramework"},
        {"version", "1.0.0"},
        {"entry", "plugin.dll"},
        {"api", {{"major", 1}, {"minMinor", 0}, {"maxMinor", 0}}},
        {"games", nlohmann::json::array({ABC_BRAND_GAME_ID})},
        {"builds", nlohmann::json::array({std::string(ABC_BRAND_GAME_ID) + "-*"})},
        {"loadPhase", "game-ready"},
        {"capabilities", nlohmann::json::array({"configuration", "ipc", "json", "ui"})},
        {"services", nlohmann::json::array({
            {{"id", pfx + "config"}, {"minVersion", 1}},
            {{"id", pfx + "localization"}, {"minVersion", 1}},
            {{"id", pfx + "ipc"}, {"minVersion", 1}},
            {{"id", pfx + "json"}, {"minVersion", 1}},
            {{"id", pfx + "profile"}, {"minVersion", 1}}
        })}
    };
    return j.dump(2);
}

std::string MakeSampleProfileJson() {
    nlohmann::json j = {
        {"schemaVersion", 1},
        {"game", ABC_BRAND_GAME_ID},
        {"module", "Game.exe"},
        {"section", ".text"},
        {"contract", "sample-v1"},
        {"layout", {{"fieldOffset", 16}}},
        {"symbols", nlohmann::json::array()}
    };
    return j.dump(2);
}

std::string MakeSampleLocaleJson() {
    nlohmann::json j = {
        {"schemaVersion", 1},
        {"locale", "zh-CN"},
        {"messages", {
            {"window.title", "示例集成插件"},
            {"plugin.description", "用于验证 ABCFramework 完整宿主链路的测试插件"}
        }}
    };
    return j.dump(2);
}

fs::path FindStoredConfigJson(const fs::path& state_dir) {
    for (const auto& entry : fs::recursive_directory_iterator(state_dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".json") {
            const auto text = ReadFile(entry.path());
            if (text.find("counter") != std::string::npos) return entry.path();
        }
    }
    return {};
}

// ---------------------------------------------------------------------------
// 1. Real C ABI plugin DLL -> PluginManager LoadAll / GameUpdate / Reload / Stop
// ---------------------------------------------------------------------------
ABC_TEST(plugin_manager_end_to_end_real_dll_lifecycle) {
    Sandbox sb("abc-plugin-e2e");
    const fs::path sample_dll(ABC_TEST_SAMPLE_PLUGIN_PATH);
    REQUIRE(fs::exists(sample_dll));

    const fs::path runtime_root = sb.root / "runtime";
    const fs::path plugins_dir = runtime_root / "plugins";
    const fs::path pkg_dir = plugins_dir / "abcframework.sample-plugin";
    fs::create_directories(pkg_dir / "locales");
    fs::create_directories(pkg_dir / "profile");

    fs::copy_file(sample_dll, pkg_dir / "plugin.dll", fs::copy_options::overwrite_existing);
    WriteFile(pkg_dir / "manifest.json", MakeSampleManifestJson());
    WriteFile(pkg_dir / "locales" / "zh-CN.json", MakeSampleLocaleJson());
    WriteFile(pkg_dir / "profile" / "compatibility.profile.json", MakeSampleProfileJson());

    auto translator = ParseHostCatalog(Locale::ZhCn).translator;
    auto hooks = std::make_shared<HookManager>(CreateMinHookBackend());
    PluginManager manager(
        runtime_root, plugins_dir, CreateCoreMemoryServices(), {}, {}, {}, {}, {}, {}, hooks, {},
        [](HotkeyDispatcher d) { return CreatePluginUiServices(std::move(d)); });
    manager.SetTranslator(translator);

    manager.LoadAll();
    const auto before_enable = manager.PluginsSummary();
    REQUIRE(before_enable.size() == 1);
    const bool enabled_ok = manager.SetEnabled("abcframework.sample-plugin", true);

    const auto summary1 = manager.PluginsSummary();
    REQUIRE(summary1.size() == 1);
    CHECK_MSG(enabled_ok && summary1[0].id == "abcframework.sample-plugin" && summary1[0].state == "active",
              summary1[0].state + ": " + summary1[0].status_reason);
    const std::uint64_t gen1 = summary1[0].generation;
    REQUIRE(gen1 >= 1);

    // Verify plugin GameUpdate runs without fault
    manager.GameUpdate(0.016);

    // Verify plugin persisted its config via host config service (default 7 -> 8)
    const fs::path cfg_file = FindStoredConfigJson(runtime_root);
    REQUIRE(!cfg_file.empty());
    REQUIRE(ReadFile(cfg_file).find("8") != std::string::npos);

    // Hot-reload bumps generation and increments persisted counter again (8 -> 9)
    REQUIRE(manager.Reload("abcframework.sample-plugin"));
    const auto summary2 = manager.PluginsSummary();
    REQUIRE(summary2.size() == 1 && summary2[0].state == "active");
    REQUIRE(summary2[0].generation > gen1);
    REQUIRE(ReadFile(cfg_file).find("9") != std::string::npos);

    // Clean stop drains generation without quarantine
    REQUIRE(manager.StopForRuntime(3000ms));
    const auto diags = manager.StopDiagnostics();
    for (const auto& d : diags) {
        CHECK_MSG(d.drained && !d.timed_out, d.reason);
    }
}

// ---------------------------------------------------------------------------
// 2. ScopedPlatformServices signature resolution & duplicate-witness rejection
// ---------------------------------------------------------------------------
__declspec(noinline) int __fastcall ScopedSigTarget(int a, int b) {
    volatile int z = a * 13 + b * 29 + 0x5678;
    return z;
}

std::string BytesToHex(const std::uint8_t* data, std::size_t n) {
    std::ostringstream oss;
    for (std::size_t i = 0; i < n; ++i) {
        if (i) oss << ' ';
        oss << std::uppercase << std::hex << std::setw(2) << std::setfill('0')
            << static_cast<unsigned>(data[i]);
    }
    return oss.str();
}

ABC_TEST(scoped_platform_services_signature_and_layout) {
    wchar_t exe_buf[MAX_PATH]{};
    REQUIRE(GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0);
    const auto exe_a = fs::path(exe_buf).filename().string();

    auto ledger = std::make_shared<ResourceLedger>();
    auto hooks = std::make_shared<HookManager>(CreateMinHookBackend(), ledger);
    ScopedPlatformServices platform(CreateCoreMemoryServices(), ledger, hooks);
    auto scope = std::make_shared<PluginScope>(ledger, "abc.test.scoped", 1);
    Sandbox sb("abc-scoped-svc");
    ScopedPluginServiceOwner owner{scope, sb.root / "state", {}};

    std::array<std::uint8_t, 20> bytes{};
    std::memcpy(bytes.data(), reinterpret_cast<const void*>(&ScopedSigTarget), bytes.size());
    const std::string pat = BytesToHex(bytes.data(), bytes.size());

    abi::StringViewV1 pats[1] = {{pat.data(), pat.size()}};
    std::uintptr_t addrs[1]{};
    std::uint32_t codes[1]{};
    const auto st = platform.ResolveSignatures(owner, exe_a, ".text", pats, 1, codes, addrs, true);
    REQUIRE(st.code == abi::kSTATUS_V1_OK);
    REQUIRE(codes[0] == abi::kSTATUS_V1_OK);
    REQUIRE(addrs[0] == reinterpret_cast<std::uintptr_t>(&ScopedSigTarget));

    // Duplicate witness IDs must be rejected with INVALID_ARGUMENT
    abi::StringViewV1 mod_v{exe_a.data(), exe_a.size()};
    abi::StringViewV1 sec_v{".text", 5};
    abi::SignatureFieldV2 field{sizeof(abi::SignatureFieldV2), {"f0", 2}, 0x10, 4};
    abi::SignatureMemberV2 member{sizeof(abi::SignatureMemberV2), 0, 0, 4, 1};
    abi::SignatureWitnessV2 dup[2] = {
        {sizeof(abi::SignatureWitnessV2), {"same", 4}, {pat.data(), pat.size()}, &member, 1},
        {sizeof(abi::SignatureWitnessV2), {"same", 4}, {pat.data(), pat.size()}, &member, 1},
    };
    abi::SignatureLayoutRequestV2 req{sizeof(req), mod_v, sec_v, &field, 1, dup, 2};
    std::uintptr_t out_a[2]{};
    std::uint32_t out_o[1]{};
    REQUIRE(platform.ResolveSignatureLayout(owner, &req, out_a, 2, out_o, 1, true).code ==
            abi::kSTATUS_V1_INVALID_ARGUMENT);
}

// ---------------------------------------------------------------------------
// 3. SafeZip extraction & path traversal confinement + SemVer ordering
// ---------------------------------------------------------------------------
ABC_TEST(safe_zip_and_semver_contracts) {
    Sandbox sb("abc-zip");

    const fs::path ok_zip = sb.root / "good.zip";
    CreateZipArchive(ok_zip, {
        {"manifest.json", "{\"id\":\"demo\"}"},
        {"locales/zh-CN.json", "{\"locale\":\"zh-CN\"}"}
    });
    const fs::path ok_dest = sb.root / "extract_ok";
    const auto r_ok = ExtractZip(ok_zip, ok_dest);
    CHECK_MSG(r_ok.Ok() && r_ok.entries == 2, r_ok.message);
    REQUIRE(ReadFile(ok_dest / "manifest.json") == "{\"id\":\"demo\"}");
    REQUIRE(ReadFile(ok_dest / "locales" / "zh-CN.json") == "{\"locale\":\"zh-CN\"}");

    // Path traversal archive must be rejected and leave nothing escaped
    const fs::path bad_zip = sb.root / "traversal.zip";
    CreateZipArchive(bad_zip, {
        {"../escaped.txt", "evil"}
    });
    const fs::path bad_dest = sb.root / "extract_bad";
    const auto r_bad = ExtractZip(bad_zip, bad_dest);
    REQUIRE(!r_bad.Ok() && r_bad.error == SafeZipError::UnsafePath);
    REQUIRE(!fs::exists(sb.root / "escaped.txt"));

    // SemVer ordering
    const auto v1 = ParseSemanticVersion("1.2.3-alpha.1");
    const auto v2 = ParseSemanticVersion("1.2.3");
    const auto v3 = ParseSemanticVersion("1.3.0");
    REQUIRE(v1.has_value() && v2.has_value() && v3.has_value());
    REQUIRE(CompareSemanticVersionPrecedence(*v1, *v2) < 0);
    REQUIRE(CompareSemanticVersionPrecedence(*v2, *v3) < 0);
    const auto range = ParseSemanticVersionRange(">=1.2.0 <2.0.0");
    REQUIRE(range.has_value() && range->Matches(*v2) && range->Matches(*v3));
}

}  // namespace

ABC_TEST_MAIN()
