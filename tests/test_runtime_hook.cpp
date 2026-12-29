#include "test_harness.hpp"

#include <abc/adapter_service_registry.hpp>
#include <abc/dispatcher.hpp>
#include <abc/hook_manager.hpp>
#include <abc/plugin_scope.hpp>
#include <abc/pointer_slot_strategy.hpp>
#include <abc/runtime_dispatchers.hpp>
#include <abc/runtime_session.hpp>
#include <abc/service_graph.hpp>

#include <Windows.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {
using namespace abc;
using namespace abc_test;

// ---------------------------------------------------------------------------
// 1. ServiceGraph topological ordering + partial failure reverse-order stop
// ---------------------------------------------------------------------------
ABC_TEST(service_graph_ordering_and_rollback) {
    std::mutex mu;
    std::vector<std::string> events;
    auto record = [&](std::string e) {
        std::lock_guard<std::mutex> lk(mu);
        events.push_back(std::move(e));
    };

    // Normal topological start & reverse-order stop
    {
        ServiceGraph graph;
        REQUIRE(graph.Register({
            "svc.base", 1, ServiceLifetime::Singleton, ServiceStartup::Blocking, ServiceAffinity::Any,
            {}, {},
            [&](std::stop_token) -> DWORD { record("start:base"); return ERROR_SUCCESS; },
            [&]() { record("stop:base"); },
        }) == ERROR_SUCCESS);
        REQUIRE(graph.Register({
            "svc.mid", 1, ServiceLifetime::Singleton, ServiceStartup::Blocking, ServiceAffinity::Any,
            {{"svc.base", 1}}, {},
            [&](std::stop_token) -> DWORD { record("start:mid"); return ERROR_SUCCESS; },
            [&]() { record("stop:mid"); },
        }) == ERROR_SUCCESS);
        REQUIRE(graph.Register({
            "svc.top", 1, ServiceLifetime::Singleton, ServiceStartup::Blocking, ServiceAffinity::Any,
            {{"svc.mid", 1}}, {{"svc.missing_opt", 1}},
            [&](std::stop_token) -> DWORD { record("start:top"); return ERROR_SUCCESS; },
            [&]() { record("stop:top"); },
        }) == ERROR_SUCCESS);

        REQUIRE(graph.Build() == ERROR_SUCCESS);
        REQUIRE(graph.StartAll() == ERROR_SUCCESS);
        REQUIRE(graph.StopAll() == ERROR_SUCCESS);

        const std::vector<std::string> expected{
            "start:base", "start:mid", "start:top",
            "stop:top", "stop:mid", "stop:base"};
        REQUIRE(events == expected);
    }

    // Partial startup failure must still allow reverse-order StopAll of Ready services
    events.clear();
    {
        ServiceGraph graph;
        REQUIRE(graph.Register({
            "svc.a", 1, ServiceLifetime::Singleton, ServiceStartup::Blocking, ServiceAffinity::Any,
            {}, {},
            [&](std::stop_token) -> DWORD { record("start:a"); return ERROR_SUCCESS; },
            [&]() { record("stop:a"); },
        }) == ERROR_SUCCESS);
        REQUIRE(graph.Register({
            "svc.b", 1, ServiceLifetime::Singleton, ServiceStartup::Blocking, ServiceAffinity::Any,
            {{"svc.a", 1}}, {},
            [&](std::stop_token) -> DWORD { record("start:b"); return ERROR_INVALID_STATE; },
            [&]() { record("stop:b"); },
        }) == ERROR_SUCCESS);

        REQUIRE(graph.Build() == ERROR_SUCCESS);
        REQUIRE(graph.StartAll() == ERROR_INVALID_STATE);
        REQUIRE(graph.StopAll() == ERROR_SUCCESS);

        const std::vector<std::string> expected{"start:a", "start:b", "stop:a"};
        REQUIRE(events == expected);
    }

    // Cycle detection rejects Build()
    {
        ServiceGraph cyclic;
        REQUIRE(cyclic.Register({
            "cyc.a", 1, ServiceLifetime::Singleton, ServiceStartup::Blocking, ServiceAffinity::Any,
            {{"cyc.b", 1}}, {}, [](std::stop_token) -> DWORD { return ERROR_SUCCESS; }, {}
        }) == ERROR_SUCCESS);
        REQUIRE(cyclic.Register({
            "cyc.b", 1, ServiceLifetime::Singleton, ServiceStartup::Blocking, ServiceAffinity::Any,
            {{"cyc.a", 1}}, {}, [](std::stop_token) -> DWORD { return ERROR_SUCCESS; }, {}
        }) == ERROR_SUCCESS);
        REQUIRE(cyclic.Build() != ERROR_SUCCESS);
    }
}

// ---------------------------------------------------------------------------
// 2. RuntimeSession + RuntimeDispatchers + worker + plugin stop + shutdown
// ---------------------------------------------------------------------------
ABC_TEST(runtime_session_lifecycle_and_dispatchers) {
    Sandbox sb("abc-rt-session");
    auto services = std::make_shared<ServiceGraph>();

    std::atomic<bool> svc_started{false};
    std::atomic<bool> svc_stopped{false};
    std::atomic<bool> worker_ran{false};
    std::atomic<bool> plugins_stopped{false};
    std::atomic<bool> shutdown_called{false};
    std::atomic<bool> on_stopped_called{false};
    std::atomic<int> worker_domain_tasks{0};

    REQUIRE(services->Register({
        "core.sample", 1, ServiceLifetime::Singleton, ServiceStartup::Blocking, ServiceAffinity::Lifecycle,
        {}, {},
        [&](std::stop_token) -> DWORD { svc_started.store(true); return ERROR_SUCCESS; },
        [&]() { svc_stopped.store(true); },
    }) == ERROR_SUCCESS);

    RuntimeStartContext ctx{};
    ctx.runtime_root = sb.root;
    ctx.log_directory = sb.root / "logs";

    RuntimeSessionOptions opts{};
    opts.services = services;
    opts.initialize = [&](std::stop_token) -> DWORD { return ERROR_SUCCESS; };
    opts.stop_plugins = [&](std::chrono::milliseconds) -> DWORD {
        plugins_stopped.store(true);
        return ERROR_SUCCESS;
    };
    opts.shutdown = [&]() { shutdown_called.store(true); };
    opts.on_stopped = [&](RuntimeSessionSnapshot snap) {
        if (snap.state == abi::kRuntimeStateStopped) {
            on_stopped_called.store(true);
        }
    };
    opts.workers.push_back({"test-worker", [&](std::stop_token st) -> DWORD {
        worker_ran.store(true);
        while (!st.stop_requested()) {
            std::this_thread::sleep_for(5ms);
        }
        return ERROR_CANCELLED;
    }});

    RuntimeSession session(ctx, std::move(opts));
    REQUIRE(session.Start() == ERROR_SUCCESS);
    REQUIRE(WaitUntil([&] { return svc_started.load() && worker_ran.load(); }));

    // Post work onto the Worker dispatcher domain while session is running
    const auto task = session.Dispatchers().Post(ExecutionDomain::Worker, "test", 1, [&]() {
        worker_domain_tasks.fetch_add(1);
    });
    REQUIRE(static_cast<bool>(task));
    REQUIRE(WaitUntil([&] { return worker_domain_tasks.load() == 1; }));

    session.RequestStop();
    REQUIRE(session.WaitForStop(3000ms));
    session.Join();

    REQUIRE(plugins_stopped.load());
    REQUIRE(svc_stopped.load());
    REQUIRE(shutdown_called.load());
    REQUIRE(on_stopped_called.load());
    REQUIRE(session.Snapshot().state == abi::kRuntimeStateStopped);
}

// ---------------------------------------------------------------------------
// 3. PluginScope callback leases + ResourceLedger LIFO teardown
// ---------------------------------------------------------------------------
ABC_TEST(plugin_scope_lease_and_ledger_lifo) {
    auto ledger = std::make_shared<ResourceLedger>();
    auto scope = std::make_shared<PluginScope>(ledger, "test.plugin.scope", 7);

    std::vector<int> cleanup_order;
    REQUIRE(scope->Register(PluginResourceKind::Task, "res.1", [&] { cleanup_order.push_back(1); }) != 0);
    REQUIRE(scope->Register(PluginResourceKind::Task, "res.2", [&] { cleanup_order.push_back(2); }) != 0);
    REQUIRE(scope->Register(PluginResourceKind::Task, "res.3", [&] { cleanup_order.push_back(3); }) != 0);
    REQUIRE(ledger->Snapshot("test.plugin.scope").size() == 3);

    {
        auto lease = scope->AcquireCallback(7);
        REQUIRE(static_cast<bool>(lease));
        REQUIRE(scope->InFlightCallbacks() == 1);
    }
    REQUIRE(scope->InFlightCallbacks() == 0);

    REQUIRE(scope->BeginStop(1000ms));
    REQUIRE(!static_cast<bool>(scope->AcquireCallback(7)));

    REQUIRE(scope->RevokeAll() == 3);
    REQUIRE(ledger->Snapshot("test.plugin.scope").empty());
    REQUIRE((cleanup_order == std::vector<int>{3, 2, 1}));
}

// ---------------------------------------------------------------------------
// 4. HookV2 multi-hook chain: priority ordering, hot detach, original bytes
// ---------------------------------------------------------------------------
using CalcFn = int(__fastcall*)(int, int);

__declspec(noinline) int __fastcall HookChainBase(int a, int b) {
    volatile int acc = a * 3 + b * 5 + 17;
    return acc;
}

std::atomic<std::uintptr_t> g_orig_hi{0};
std::atomic<std::uintptr_t> g_orig_mid{0};
std::atomic<std::uintptr_t> g_orig_lo{0};
std::mutex g_order_mu;
std::vector<std::string> g_call_order;

void RecordCall(const char* tag) {
    std::lock_guard<std::mutex> lk(g_order_mu);
    g_call_order.emplace_back(tag);
}

int __fastcall DetourHigh(int a, int b) {
    RecordCall("high");
    auto next = reinterpret_cast<CalcFn>(g_orig_hi.load(std::memory_order_acquire));
    return next(a + 1, b) + 100;
}

int __fastcall DetourMid(int a, int b) {
    RecordCall("mid");
    auto next = reinterpret_cast<CalcFn>(g_orig_mid.load(std::memory_order_acquire));
    return next(a, b + 1) + 10;
}

int __fastcall DetourLow(int a, int b) {
    RecordCall("low");
    auto next = reinterpret_cast<CalcFn>(g_orig_lo.load(std::memory_order_acquire));
    return next(a, b) + 1;
}

ABC_TEST(hook_v2_chain_priority_hot_detach_and_original_bytes) {
    std::array<std::uint8_t, 16> raw_prologue{};
    std::memcpy(raw_prologue.data(), reinterpret_cast<const void*>(&HookChainBase), raw_prologue.size());

    auto ledger = std::make_shared<ResourceLedger>();
    HookManager hooks(CreateMinHookBackend(), ledger);

    const int baseline = HookChainBase(2, 4);
    REQUIRE(baseline == 2 * 3 + 4 * 5 + 17);

    // Default-disabled creation must not alter behavior yet
    HookCreateInfo hi{}, mid{}, lo{};
    REQUIRE(hooks.CreateHook("owner.lo", 1, "lo", reinterpret_cast<void*>(&HookChainBase),
                             reinterpret_cast<void*>(&DetourLow), &lo, HookOptions{.priority = 10}));
    REQUIRE(hooks.CreateHook("owner.hi", 1, "hi", reinterpret_cast<void*>(&HookChainBase),
                             reinterpret_cast<void*>(&DetourHigh), &hi, HookOptions{.priority = 100}));
    REQUIRE(hooks.CreateHook("owner.mid", 1, "mid", reinterpret_cast<void*>(&HookChainBase),
                             reinterpret_cast<void*>(&DetourMid), &mid, HookOptions{.priority = 50}));
    g_orig_hi.store(hi.original, std::memory_order_release);
    g_orig_mid.store(mid.original, std::memory_order_release);
    g_orig_lo.store(lo.original, std::memory_order_release);

    REQUIRE(HookChainBase(2, 4) == baseline);

    // Enable all three -> high(100) -> mid(50) -> low(10) -> base
    REQUIRE(hooks.EnableOwner("owner.lo", 1));
    REQUIRE(hooks.EnableOwner("owner.mid", 1));
    REQUIRE(hooks.EnableOwner("owner.hi", 1));

    g_call_order.clear();
    const int chained = HookChainBase(2, 4);
    REQUIRE(chained == 162);
    REQUIRE((g_call_order == std::vector<std::string>{"high", "mid", "low"}));

    // ReadOriginalBytes must expose pristine bytes while hooked
    std::array<std::uint8_t, 16> readback{};
    REQUIRE(hooks.ReadOriginalBytes(reinterpret_cast<std::uintptr_t>(&HookChainBase),
                                    readback.data(), readback.size()));
    REQUIRE(readback == raw_prologue);

    // Hot-detach middle hook while outer & inner remain active
    REQUIRE(hooks.RemoveOwner("owner.mid", 1));
    g_call_order.clear();
    const int after_mid_remove = HookChainBase(2, 4);
    REQUIRE(after_mid_remove == 147);
    REQUIRE((g_call_order == std::vector<std::string>{"high", "low"}));

    // Clean teardown restores original function behavior
    REQUIRE(hooks.RemoveOwner("owner.hi", 1));
    REQUIRE(hooks.RemoveOwner("owner.lo", 1));
    REQUIRE(HookChainBase(2, 4) == baseline);
    REQUIRE(hooks.Snapshot().empty());
}

// ---------------------------------------------------------------------------
// 5. HookV2 PointerSlot strategy + AdapterServiceRegistry
// ---------------------------------------------------------------------------
using SlotFn = int(__fastcall*)(int);
int __fastcall SlotBase(int x) { return x * 2; }
std::atomic<std::uintptr_t> g_slot_orig{0};
int __fastcall SlotDetour(int x) {
    auto fn = reinterpret_cast<SlotFn>(g_slot_orig.load(std::memory_order_acquire));
    return fn(x) + 5;
}

ABC_TEST(hook_v2_pointer_slot_and_adapter_registry) {
    SlotFn table_slot = &SlotBase;
    HookManager hooks(CreateMinHookBackend());
    const TargetKey key{HookTargetKind::PointerSlot, reinterpret_cast<std::uintptr_t>(&table_slot), 0};
    HookCreateInfo info{};
    REQUIRE(hooks.CreateManagedHook(
        "owner.slot", 1, "slot-hook", key,
        reinterpret_cast<void*>(&SlotDetour),
        [&]() { return CreatePointerSlotStrategy(reinterpret_cast<std::uintptr_t>(&table_slot)); },
        &info));
    g_slot_orig.store(info.original, std::memory_order_release);
    REQUIRE(table_slot(10) == 20);
    REQUIRE(hooks.EnableOwner("owner.slot", 1));
    REQUIRE(table_slot(10) == 25);
    REQUIRE(hooks.RemoveOwner("owner.slot", 1));
    REQUIRE(table_slot(10) == 20);

    // AdapterServiceRegistry publish/query/revoke contract
    struct DummyService {
        std::uint32_t struct_size{sizeof(DummyService)};
        std::uint32_t service_version{2};
        void* user{};
    } dummy{};
    AdapterServiceRegistry reg;
    REQUIRE(reg.Publish("test.adapter.svc", 2, &dummy));
    REQUIRE(reg.Query("test.adapter.svc", 1) == &dummy);
    REQUIRE(reg.Query("test.adapter.svc", 3) == nullptr);
    REQUIRE(reg.Revoke("test.adapter.svc", &dummy));
    REQUIRE(reg.Query("test.adapter.svc", 1) == nullptr);
}

}  // namespace

ABC_TEST_MAIN()
