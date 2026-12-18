#include "backend_internal.hpp"
#include <abc/render/dx11/discovery.hpp>
#include <abc/render/dx11/proxy_swap_chain.hpp>
#include <fstream>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace render::dx11 {
namespace {

constexpr SwapChainHookLabels kNativeLabels{
    "present", "present1", "resize-buffers", "resize-buffers1"};
constexpr SwapChainHookLabels kProxyLabels{
    "proxy-present", "proxy-present1", "proxy-resize-buffers", "proxy-resize-buffers1"};

bool InstallDxgiHooks(EmbeddedState& state) {
    const HookTargets targets = DiscoverD3D11HookTargets(state.identity.discovery_window_class);
    return targets && InstallSwapChainHookSet(state, targets, kNativeLabels) ==
        EmbeddedHookInstallResult::Installed;
}

void ReleaseBridgeModule(RenderState& native) noexcept {
    if (const HMODULE module = std::exchange(native.bridge_module, nullptr)) FreeLibrary(module);
}

bool InstallBridgeHooks(EmbeddedState& state, const ProxySwapChainBridge& bridge) {
    auto& native = Native(state);
    auto* const table = bridge.vtable;
    native.bridge_module = bridge.module;
    native.bridge_vtable.store(table, std::memory_order_release);
    HookTargets targets;
    targets.present = table[8];
    targets.resize_buffers = table[13];
    targets.resize_buffers1 = table[39];
    targets.present1 = table[22];
    const auto result = InstallSwapChainHookSet(state, targets, kProxyLabels, true);
    // A hook that could not be taken back may still present this borrowed
    // chain. Retain both its identity and module until all callbacks drain.
    if (result == EmbeddedHookInstallResult::RolledBack) {
        native.bridge_vtable.store(nullptr, std::memory_order_release);
        ReleaseBridgeModule(native);
    }
    return result == EmbeddedHookInstallResult::Installed;
}

bool ProbeGateOpen(EmbeddedState& state) noexcept {
    auto& native = Native(state);
    const auto presents = state.proxy_present_calls.load(std::memory_order_relaxed);
    const auto ticks = state.game_tick_calls.load(std::memory_order_relaxed);
    if (presents != native.probe_presents) {
        native.probe_presents = presents;
        native.probe_ticks = ticks;
    }
    // Count frames, not elapsed loading time. A missing frame clock permits
    // the worker-only WARP probe after the original sixty-second grace.
    if (ticks == 0 && presents == 0) {
        return std::chrono::steady_clock::now() >= native.probe_no_clock;
    }
    return ticks - native.probe_ticks >= 300;
}

} // namespace

bool Backend::InstallHooks(EmbeddedState& state) {
    bool installed{};
    bool proxy_hooked{};
    if (native_.proxy_swap_chain_support) {
        const auto bridge = FindProxySwapChainBridge();
        if (bridge.vtable != nullptr) {
            proxy_hooked = InstallBridgeHooks(state, bridge);
            native_.dxgi_deferred = true;
            // Even a rolled-back bridge set defers the unsafe factory probe.
            installed = true;
        }
    }
    if (!native_.dxgi_deferred) installed = InstallDxgiHooks(state);
    native_.probe_presents = state.proxy_present_calls.load(std::memory_order_relaxed);
    native_.probe_ticks = state.game_tick_calls.load(std::memory_order_relaxed);
    native_.probe_no_clock = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    std::ofstream(state.root / state.identity.platform_log_file, std::ios::app)
        << "pid=" << GetCurrentProcessId() << " dxgi_present_hooks="
        << (native_.dxgi_deferred ? "deferred" : installed ? "1" : "0")
        << " discovery_driver=warp plugins_decoupled=1 proxy_bridge="
        << (proxy_hooked ? 1 : 0) << '\n';
    return installed;
}

void Backend::WorkerTick(EmbeddedState& state) {
    if (!native_.dxgi_deferred || !ProbeGateOpen(state)) return;
    native_.dxgi_deferred = false;
    const bool hooked = InstallDxgiHooks(state);
    std::ofstream(state.root / state.identity.platform_log_file, std::ios::app)
        << "pid=" << GetCurrentProcessId() << " dxgi_present_hooks="
        << (hooked ? 1 : 0) << " (the proxy bridge is not presenting)\n";
}

void Backend::ReleaseHookResources(EmbeddedState&) noexcept {
    native_.bridge_vtable.store(nullptr, std::memory_order_release);
    // Called only after hooks and graphics have both released the module.
    ReleaseBridgeModule(native_);
}

} // namespace render::dx11
ABC_NAMESPACE_END
