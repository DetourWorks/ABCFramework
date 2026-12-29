#include "test_harness.hpp"

#include <abc/hook_manager.hpp>
#include <abc/unity/dispatch_tick_hook.hpp>
#include <abc/unity/method_image_filter.hpp>
#include <abc/unity/unity_build_profile.hpp>

#include <nlohmann/json.hpp>

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>

namespace {
using namespace abc;
using namespace abc::unity;
using namespace abc_test;

std::string BytesToHex(const std::uint8_t* data, std::size_t n) {
    std::ostringstream oss;
    for (std::size_t i = 0; i < n; ++i) {
        if (i) oss << ' ';
        oss << std::uppercase << std::hex << std::setw(2) << std::setfill('0')
            << static_cast<unsigned>(data[i]);
    }
    return oss.str();
}

__declspec(noinline) void __fastcall UnityTickProbeTarget(const void* marker) {
    volatile std::uintptr_t v = reinterpret_cast<std::uintptr_t>(marker) ^ 0x1357u;
    static_cast<void>(v);
}

ABC_TEST(unity_build_profile_load_and_resolve) {
    wchar_t exe_buf[MAX_PATH]{};
    REQUIRE(GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0);
    const auto exe_w = fs::path(exe_buf).filename().wstring();
    const std::string exe_a(exe_w.begin(), exe_w.end());
    const auto exe_base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto target_addr = reinterpret_cast<std::uintptr_t>(&UnityTickProbeTarget);

    std::array<std::uint8_t, 12> prologue{};
    std::memcpy(prologue.data(), reinterpret_cast<const void*>(target_addr), prologue.size());

    nlohmann::json doc = {
        {"schema", 1},
        {"profiles", nlohmann::json::array({{
            {"id", "AbcTest-Unity-1"},
            {"gameAssembly", exe_a},
            {"methods", {
                {"unity.playerloop.dispatch", {
                    {"type", "Test.Loop"},
                    {"method", "Tick"},
                    {"static", true},
                    {"returnType", "System.Void"},
                    {"parameterTypes", nlohmann::json::array()},
                    {"parameterCount", 0},
                    {"rva", target_addr - exe_base},
                    {"prologue", BytesToHex(prologue.data(), prologue.size())}
                }}
            }}
        }})}
    };

    Sandbox sb("abc-unity-prof");
    const fs::path prof_path = sb.root / "unity-profile.json";
    WriteFile(prof_path, doc.dump(2));

    std::string err;
    const auto profile = UnityBuildProfile::LoadFromFile(
        prof_path, &err, nullptr, "unity.playerloop.dispatch");
    CHECK_MSG(profile.Valid(), err);
    REQUIRE(profile.BuildId() == "AbcTest-Unity-1");

    const auto resolved = profile.Resolve("unity.playerloop.dispatch");
    CHECK_MSG(resolved.resolved && resolved.address == target_addr, resolved.how);
    REQUIRE(!profile.MethodKeys().empty());
    REQUIRE(!profile.PrologueFor("unity.playerloop.dispatch").empty());
}

ABC_TEST(unity_dispatch_tick_hook_lifecycle_and_failure_diagnostics) {
    wchar_t exe_buf[MAX_PATH]{};
    REQUIRE(GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0);
    const auto exe_w = fs::path(exe_buf).filename().wstring();
    const std::string exe_a(exe_w.begin(), exe_w.end());
    const auto exe_base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto target_addr = reinterpret_cast<std::uintptr_t>(&UnityTickProbeTarget);

    std::array<std::uint8_t, 12> prologue{};
    std::memcpy(prologue.data(), reinterpret_cast<const void*>(target_addr), prologue.size());

    nlohmann::json doc = {
        {"schema", 1},
        {"profiles", nlohmann::json::array({{
            {"id", "AbcTest-Unity-Tick"},
            {"gameAssembly", exe_a},
            {"methods", {
                {"unity.playerloop.dispatch", {
                    {"type", "Test.Loop"},
                    {"method", "Tick"},
                    {"static", true},
                    {"returnType", "System.Void"},
                    {"parameterTypes", nlohmann::json::array()},
                    {"parameterCount", 0},
                    {"rva", target_addr - exe_base},
                    {"prologue", BytesToHex(prologue.data(), prologue.size())}
                }}
            }}
        }})}
    };

    Sandbox sb("abc-unity-tick");
    const fs::path prof_path = sb.root / "unity-tick.json";
    WriteFile(prof_path, doc.dump(2));

    {
        auto hooks = std::make_shared<HookManager>(CreateMinHookBackend());
        std::atomic<int> ticks{0};
        DispatchTickHook tick_hook(
            prof_path, "unity.playerloop.dispatch",
            [&](double) { ticks.fetch_add(1); },
            hooks, "abc.unity.tick");
        CHECK_MSG(tick_hook.Start(), tick_hook.LastError());
        UnityTickProbeTarget(nullptr);
        UnityTickProbeTarget(reinterpret_cast<const void*>(1));
        REQUIRE(ticks.load() >= 1);
        tick_hook.Stop();
    }

    {
        struct FailingHookBackend final : HookBackend {
            bool Initialize() noexcept override { return true; }
            void Uninitialize() noexcept override {}
            bool Create(void*, void*, void**, HookBackendError* e) noexcept override {
                if (e) e->detail = "forced backend rejection";
                return false;
            }
            bool Enable(void*, HookBackendError*) noexcept override { return false; }
            bool Disable(void*, HookBackendError*) noexcept override { return false; }
            bool Remove(void*, HookBackendError*, std::chrono::steady_clock::time_point) noexcept override { return true; }
        };

        auto bad_hooks = std::make_shared<HookManager>(std::make_unique<FailingHookBackend>());
        DispatchTickHook bad_tick(
            prof_path, "unity.playerloop.dispatch", [](double) {}, bad_hooks, "abc.unity.fail");
        REQUIRE(!bad_tick.Start());
        REQUIRE(bad_tick.LastError().find("0x") != std::string::npos);
    }
}

ABC_TEST(unity_method_image_filter) {
    const std::string raw = "Assembly-CSharp.dll; UnityEngine.CoreModule.dll , Game.Logic.dll";
    const auto parts = SplitMethodImageFilter(raw.data(), static_cast<std::uint32_t>(raw.size()));
    REQUIRE(parts.size() == 3);
    REQUIRE(parts[0] == "Assembly-CSharp.dll");
    REQUIRE(parts[1] == "UnityEngine.CoreModule.dll");
    REQUIRE(parts[2] == "Game.Logic.dll");
}

}  // namespace

ABC_TEST_MAIN()
