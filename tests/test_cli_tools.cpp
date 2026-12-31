#include "test_harness.hpp"

#include <abc/cli/diagnostic_cli.hpp>
#include <abc/cli/plugin_cli.hpp>

#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

namespace {
using namespace abc;
using namespace abc::cli;
using namespace abc_test;

struct CaptureCerr final {
    std::ostringstream buffer;
    std::streambuf* saved{};
    CaptureCerr() : saved(std::cerr.rdbuf(buffer.rdbuf())) {}
    ~CaptureCerr() { std::cerr.rdbuf(saved); }
    std::string Str() const { return buffer.str(); }
};

struct CaptureCout final {
    std::ostringstream buffer;
    std::streambuf* saved{};
    CaptureCout() : saved(std::cout.rdbuf(buffer.rdbuf())) {}
    ~CaptureCout() { std::cout.rdbuf(saved); }
    std::string Str() const { return buffer.str(); }
};

void WriteMinimalPlugin(const fs::path& dir, std::string_view id = "abcframework.cli-test") {
    fs::create_directories(dir);
    // Copy the real compiled test sample plugin DLL so validation inspects a valid PE image.
    fs::copy_file(ABC_TEST_SAMPLE_PLUGIN_PATH, dir / L"plugin.dll",
        fs::copy_options::overwrite_existing);
    const std::string pfx = ABC_BRAND_SERVICE_PFX;
    std::string manifest = R"({
  "schemaVersion": 2,
  "id": ")" + std::string(id) + R"(",
  "name": "Sample Test Plugin",
  "description": "CLI validation test plugin",
  "author": "ABCFramework",
  "version": "1.0.0",
  "entry": "plugin.dll",
  "api": { "major": 1, "minMinor": 0, "maxMinor": 0 },
  "games": [")" + std::string(ABC_BRAND_GAME_ID) + R"("],
  "builds": [")" + std::string(ABC_BRAND_GAME_ID) + R"(-*"],
  "loadPhase": "game-ready",
  "capabilities": ["configuration", "ipc", "json", "ui"],
  "services": [
    { "id": ")" + pfx + R"(config", "minVersion": 1 },
    { "id": ")" + pfx + R"(localization", "minVersion": 1 },
    { "id": ")" + pfx + R"(ipc", "minVersion": 1 },
    { "id": ")" + pfx + R"(json", "minVersion": 1 },
    { "id": ")" + pfx + R"(profile", "minVersion": 1 }
  ]
})";
    WriteFile(dir / L"manifest.json", manifest);
    WriteFile(dir / L"locales" / L"zh-CN.json", R"({"schemaVersion":1,"locale":"zh-CN","messages":{"window.title":"示例"}})");
}

int CallDiag(std::vector<std::wstring> args, const DiagnosticCliSpec& spec) {
    std::vector<wchar_t*> argv;
    argv.reserve(args.size());
    for (auto& s : args) argv.push_back(s.data());
    return RunDiagnosticCli(static_cast<int>(argv.size()), argv.data(), spec);
}

int CallPlugin(std::vector<std::wstring> args, const PluginCliSpec& spec) {
    std::vector<wchar_t*> argv;
    argv.reserve(args.size());
    for (auto& s : args) argv.push_back(s.data());
    return RunPluginCli(static_cast<int>(argv.size()), argv.data(), spec);
}

ABC_TEST(cli_diagnostic_usage_override_and_bad_pid) {
    DiagnosticCliSpec spec;
    spec.tool_name = "test-cli";
    spec.brand_name = "TestBrand";
    spec.usage_override = "CUSTOM_USAGE_MARKER\n";

    {
        CaptureCerr err;
        REQUIRE(CallDiag({L"test-cli"}, spec) == 2);
        REQUIRE(err.Str().find("CUSTOM_USAGE_MARKER") != std::string::npos);
    }
    for (const wchar_t* bad : {L"abc", L"0", L"-5", L"9999999999999"}) {
        CaptureCerr err;
        REQUIRE(CallDiag({L"test-cli", L"--pid", bad, L"ping"}, spec) == 2);
    }
}

ABC_TEST(cli_diagnostic_custom_pipe_resolver_abort) {
    DWORD seen_pid = 0;
    DiagnosticCliSpec spec;
    spec.tool_name = "test-cli";
    spec.resolve_pipe_name = [&](DWORD pid, DWORD& win32_error) -> std::wstring {
        seen_pid = pid;
        win32_error = ERROR_ACCESS_DENIED;
        return {};
    };
    CaptureCerr err;
    REQUIRE(CallDiag({L"test-cli", L"--pid", L"4242", L"ping"}, spec) == 3);
    REQUIRE(seen_pid == 4242);
}

ABC_TEST(cli_plugin_validate_pack_overwrite_and_bundle) {
    Sandbox box("abc-cli-plugin");
    const fs::path src = box.root / L"src-plugin";
    WriteMinimalPlugin(src);

    PluginCliSpec allow_replace;
    allow_replace.tool_name = "test-plugin";
    allow_replace.bundle_extension = ".testpkg";
    allow_replace.replace_existing_output = true;

    PluginCliSpec refuse_replace = allow_replace;
    refuse_replace.replace_existing_output = false;

    // 1. Validate succeeds.
    {
        CaptureCout out;
        CaptureCerr err;
        const int rc = CallPlugin({L"test-plugin", L"validate", src.wstring()}, allow_replace);
        CHECK_MSG(rc == 0, err.Str());
    }

    // 2. Custom validate_manifest hook rejecting returns exit 2.
    {
        PluginCliSpec rejecting = allow_replace;
        rejecting.validate_manifest = [](const PluginManifest&) { return false; };
        CaptureCerr err;
        REQUIRE(CallPlugin({L"test-plugin", L"validate", src.wstring()}, rejecting) == 2);
    }

    // 3. Invalid manifest fails validation.
    const fs::path bad_src = box.root / L"bad-plugin";
    WriteFile(bad_src / L"manifest.json", "{not json");
    {
        CaptureCerr err;
        REQUIRE(CallPlugin({L"test-plugin", L"validate", bad_src.wstring()}, allow_replace) == 2);
    }

    // 4. Pack succeeds, refuse_replace refuses overwrite, allow_replace succeeds.
    const fs::path packed = box.root / L"packed";
    const fs::path packed_pkg = packed / L"abcframework.cli-test";
    {
        CaptureCout out;
        CaptureCerr err;
        REQUIRE(CallPlugin({L"test-plugin", L"pack", src.wstring(), L"--output", packed.wstring()},
            refuse_replace) == 0);
        REQUIRE(fs::exists(packed_pkg / L"manifest.json"));
        REQUIRE(fs::exists(packed_pkg / L"plugin.dll"));
    }
    {
        CaptureCerr err;
        REQUIRE(CallPlugin({L"test-plugin", L"pack", src.wstring(), L"--output", packed.wstring()},
            refuse_replace) == 2);
    }
    {
        CaptureCout out;
        CaptureCerr err;
        REQUIRE(CallPlugin({L"test-plugin", L"pack", src.wstring(), L"--output", packed.wstring()},
            allow_replace) == 0);
    }

    // 5. Bundle creates a non-empty archive outside the input package.
    const fs::path bundle = box.root / L"out.testpkg";
    {
        CaptureCout out;
        CaptureCerr err;
        REQUIRE(CallPlugin({L"test-plugin", L"bundle", packed_pkg.wstring(), L"--output", bundle.wstring()},
            allow_replace) == 0);
        REQUIRE(fs::exists(bundle));
        REQUIRE(fs::file_size(bundle) > 0);
    }

    // 6. Wrong arity prints usage and returns 1.
    {
        CaptureCerr err;
        REQUIRE(CallPlugin({L"test-plugin"}, allow_replace) == 1);
    }
}

}  // namespace

ABC_TEST_MAIN()
