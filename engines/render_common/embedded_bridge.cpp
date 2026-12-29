#include <abc/render/embedded_host.hpp>
#include <abc/render/embedded_present_scope.hpp>
#include <abc/render_config.hpp>
#include <abc/host_ui_service.hpp>
#include <abc/embedded_ui_session.hpp>
#include <abc/platform_ui_theme.hpp>
#include <abc/reliable_storage.hpp>
#include <abc/thread_local_value.hpp>
#include <abc/imgui_win32_loader.hpp>
#include <algorithm>
#include <fstream>
#include <thread>
#include <sstream>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace render {
std::atomic<EmbeddedState *> g_state{};
namespace {
// Only a permanently retained generation may be inspected without a render
// lease. The active worker can disappear as soon as its last callback drains.
std::atomic<const EmbeddedState *> g_quarantined_state{};
ThreadLocalScalar<bool> g_present_active;
ThreadLocalScalar<bool> g_resize_active;
std::atomic_bool g_performance_diagnostics_enabled{};
std::atomic<std::shared_ptr<HookManager>> g_hooks;
struct DispatchSource {
    std::shared_ptr<HookManager> hooks;
    PresentFn present{};
    Present1Fn present1{};
    ResizeBuffersFn resize{};
    ResizeBuffers1Fn resize1{};
    std::array<std::uint64_t, 4> ids{};
};
std::atomic<std::shared_ptr<const DispatchSource>> g_native_dispatch;
std::atomic<std::shared_ptr<const DispatchSource>> g_proxy_dispatch;
} // namespace
bool InPresentCallback() noexcept {
    return g_present_active.Get();
}
HookManager::CallbackLease AcquireRendererHookLease(std::uint64_t id) noexcept {
    const auto hooks = g_hooks.load(std::memory_order_acquire);
    return hooks ? hooks->AcquireCallback(id) : HookManager::CallbackLease{};
}
PerformanceTimer::PerformanceTimer(EmbeddedPerformanceProbe &p, EmbeddedPerformanceStage stage,
                                   bool sampled) noexcept
    : performance_(sampled ? &p : nullptr), stage_(stage),
      started_(sampled ? std::chrono::steady_clock::now()
                       : std::chrono::steady_clock::time_point{}) {}
PerformanceTimer::~PerformanceTimer() {
    Stop();
}
void PerformanceTimer::Stop() noexcept {
    if (performance_) {
        performance_->Record(stage_, std::chrono::steady_clock::now() - started_);
        performance_ = nullptr;
    }
}
void EmbeddedPerformanceProbe::SetEnabled(const bool enabled) noexcept {
    const bool previous = enabled_.exchange(enabled, std::memory_order_acq_rel);
    g_performance_diagnostics_enabled.store(enabled, std::memory_order_release);

    if (previous == enabled)
        return;
    last_present_nanoseconds_.store(0, std::memory_order_relaxed);
    last_game_tick_nanoseconds_.store(0, std::memory_order_relaxed);
    reset_requested_.store(true, std::memory_order_release);
}

bool EmbeddedPerformanceProbe::Enabled() const noexcept {
    return enabled_.load(std::memory_order_relaxed);
}

void EmbeddedPerformanceProbe::ObservePresent() noexcept {
    if (!Enabled())
        return;
    present_calls_.fetch_add(1, std::memory_order_relaxed);
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    const auto previous = last_present_nanoseconds_.exchange(now, std::memory_order_relaxed);
    if (previous > 0 && now > previous) {
        Record(EmbeddedPerformanceStage::PresentInterval, std::chrono::nanoseconds(now - previous));
    }
}

void EmbeddedPerformanceProbe::ObserveExecute() noexcept {
    if (!Enabled())
        return;
    execute_calls_.fetch_add(1, std::memory_order_relaxed);
}

bool EmbeddedPerformanceProbe::SampleRender() noexcept {
    if (!Enabled())
        return false;
    render_calls_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool EmbeddedPerformanceProbe::SampleGameTick() noexcept {
    if (!Enabled())
        return false;
    game_tick_calls_.fetch_add(1, std::memory_order_relaxed);
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    const auto previous = last_game_tick_nanoseconds_.exchange(now, std::memory_order_relaxed);
    if (previous > 0 && now > previous) {
        Record(EmbeddedPerformanceStage::GameTickInterval,
               std::chrono::nanoseconds(now - previous));
    }
    return true;
}

void EmbeddedPerformanceProbe::Record(const EmbeddedPerformanceStage stage,
                                      const std::chrono::steady_clock::duration elapsed) noexcept {
    if (!Enabled())
        return;
    const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    if (nanoseconds < 0)
        return;
    auto &bucket = buckets_[static_cast<std::size_t>(stage)];
    const auto value = static_cast<std::uint64_t>(nanoseconds);
    if (stage == EmbeddedPerformanceStage::PresentInterval) {
        if (elapsed >= std::chrono::milliseconds(25)) {
            present_gap_over_25ms_.fetch_add(1, std::memory_order_relaxed);
        }
        if (elapsed >= std::chrono::milliseconds(50)) {
            present_gap_over_50ms_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    bucket.total_nanoseconds.fetch_add(value, std::memory_order_relaxed);
    std::uint64_t maximum = bucket.maximum_nanoseconds.load(std::memory_order_relaxed);
    while (maximum < value &&
           !bucket.maximum_nanoseconds.compare_exchange_weak(
               maximum, value, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
    std::uint64_t window_maximum =
        bucket.window_maximum_nanoseconds.load(std::memory_order_relaxed);
    while (window_maximum < value &&
           !bucket.window_maximum_nanoseconds.compare_exchange_weak(
               window_maximum, value, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
    bucket.window_total_nanoseconds.fetch_add(value, std::memory_order_relaxed);
    bucket.window_samples.fetch_add(1, std::memory_order_relaxed);
    bucket.samples.fetch_add(1, std::memory_order_release);
}

void EmbeddedPerformanceProbe::RecordMaintenance(
    const std::chrono::steady_clock::duration elapsed) noexcept {
    if (!Enabled())
        return;
    maintenance_calls_.fetch_add(1, std::memory_order_relaxed);
    Record(EmbeddedPerformanceStage::WorkerMaintenance, elapsed);
}

void EmbeddedPerformanceProbe::RecordPersistence(
    const std::chrono::steady_clock::duration elapsed) noexcept {
    if (!Enabled())
        return;
    persistence_calls_.fetch_add(1, std::memory_order_relaxed);
    Record(EmbeddedPerformanceStage::WorkerPersist, elapsed);
}

void EmbeddedPerformanceProbe::Publish(const std::shared_ptr<StructuredLogger> &logger) noexcept {
    if (reset_requested_.exchange(false, std::memory_order_acq_rel)) {
        for (auto &bucket : buckets_) {
            bucket.samples.store(0, std::memory_order_relaxed);
            bucket.total_nanoseconds.store(0, std::memory_order_relaxed);
            bucket.maximum_nanoseconds.store(0, std::memory_order_relaxed);
            bucket.window_samples.store(0, std::memory_order_relaxed);
            bucket.window_total_nanoseconds.store(0, std::memory_order_relaxed);
            bucket.window_maximum_nanoseconds.store(0, std::memory_order_relaxed);
        }
        present_calls_.store(0, std::memory_order_relaxed);
        execute_calls_.store(0, std::memory_order_relaxed);
        render_calls_.store(0, std::memory_order_relaxed);
        game_tick_calls_.store(0, std::memory_order_relaxed);
        maintenance_calls_.store(0, std::memory_order_relaxed);
        persistence_calls_.store(0, std::memory_order_relaxed);
        present_gap_over_25ms_.store(0, std::memory_order_relaxed);
        present_gap_over_50ms_.store(0, std::memory_order_relaxed);
        last_publish_ = {};
    }
    if (!Enabled() || logger == nullptr)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (last_publish_ == std::chrono::steady_clock::time_point{}) {
        last_publish_ = now;
        return;
    }
    if (now - last_publish_ < std::chrono::seconds(2))
        return;
    last_publish_ = now;

    static constexpr std::array<std::string_view,
                                static_cast<std::size_t>(EmbeddedPerformanceStage::Count)>
        names{"present_interval",
              "present_lease",
              "present_render",
              "present_original",
              "present_tail",
              "execute_lease",
              "execute_capture",
              "execute_original",
              "render_lock_wait",
              "render_setup",
              "render_fence_wait",
              "render_frame_reset",
              "render_ui",
              "render_prepare_lock_wait",
              "render_prepare_locked",
              "render_frame_begin",
              "render_draw_lock_wait",
              "render_input",
              "render_platform_ui",
              "render_plugin_draw",
              "render_capture",
              "render_finalize",
              "render_commands",
              "render_submit",
              "render_total",
              "game_pump",
              "game_plugin_lock_wait",
              "game_plugin_update",
              ABC_RENDER_GAME_EXTENSION_METRIC,
              "game_total",
              "game_tick_interval",
              "worker_plugin_lock_wait",
              "worker_plugin_maintenance",
              "worker_retry_services",
              "worker_poll_changes",
              "worker_maintenance",
              "worker_persist",
              "platform_ui_submission_lock_wait",
              "platform_ui_operation_lock_wait",
              "platform_ui_window_state",
              "platform_ui_refresh_catalog",
              "platform_ui_runtime_plugins",
              "platform_ui_build_snapshot",
              "platform_ui_repository_snapshot",
              "platform_ui_service_graph_snapshot",
              "platform_ui_adapter_services_snapshot",
              ABC_RENDER_COMPATIBILITY_METRIC,
              "platform_ui_model_publish",
              "platform_ui_settings_refresh",
              "platform_ui_refresh_total",
              "platform_ui_frame_setup",
              "platform_ui_management_shell",
              "platform_ui_popups",
              "platform_ui_window_persist"};
    try {
        LogDetails details;
        details.thread_domain = LogThreadDomain::Worker;
        details.event_id = "performance.embedded";
        details.fields.push_back(
            {"present_calls", std::to_string(present_calls_.load(std::memory_order_relaxed))});
        details.fields.push_back(
            {"execute_calls", std::to_string(execute_calls_.load(std::memory_order_relaxed))});
        details.fields.push_back(
            {"render_calls", std::to_string(render_calls_.load(std::memory_order_relaxed))});
        details.fields.push_back(
            {"game_tick_calls", std::to_string(game_tick_calls_.load(std::memory_order_relaxed))});
        details.fields.push_back({"maintenance_calls", std::to_string(maintenance_calls_.load(
                                                           std::memory_order_relaxed))});
        details.fields.push_back({"persistence_calls", std::to_string(persistence_calls_.load(
                                                           std::memory_order_relaxed))});
        details.fields.push_back(
            {"present_gap_over_25ms_window",
             std::to_string(present_gap_over_25ms_.exchange(0, std::memory_order_acq_rel))});
        details.fields.push_back(
            {"present_gap_over_50ms_window",
             std::to_string(present_gap_over_50ms_.exchange(0, std::memory_order_acq_rel))});
        for (std::size_t index = 0; index < buckets_.size(); ++index) {
            auto &bucket = buckets_[index];
            const std::uint64_t samples = bucket.samples.load(std::memory_order_acquire);
            const std::uint64_t total = bucket.total_nanoseconds.load(std::memory_order_relaxed);
            const std::uint64_t maximum =
                bucket.maximum_nanoseconds.load(std::memory_order_relaxed);
            const std::uint64_t window_samples =
                bucket.window_samples.exchange(0, std::memory_order_acq_rel);
            const std::uint64_t window_total =
                bucket.window_total_nanoseconds.exchange(0, std::memory_order_acq_rel);
            const std::uint64_t window_maximum =
                bucket.window_maximum_nanoseconds.exchange(0, std::memory_order_acq_rel);
            if (samples == 0)
                continue;
            const std::string prefix(names[index]);
            details.fields.push_back({prefix + "_samples", std::to_string(samples)});
            details.fields.push_back(
                {prefix + "_avg_us", std::to_string(static_cast<double>(total) /
                                                    static_cast<double>(samples) / 1000.0)});
            details.fields.push_back(
                {prefix + "_max_us", std::to_string(static_cast<double>(maximum) / 1000.0)});
            details.fields.push_back({prefix + "_window_samples", std::to_string(window_samples)});
            details.fields.push_back({prefix + "_window_total_us",
                                      std::to_string(static_cast<double>(window_total) / 1000.0)});
            details.fields.push_back(
                {prefix + "_window_avg_us",
                 std::to_string(window_samples == 0
                                    ? 0.0
                                    : static_cast<double>(window_total) /
                                          static_cast<double>(window_samples) / 1000.0)});
            details.fields.push_back(
                {prefix + "_window_max_us",
                 std::to_string(static_cast<double>(window_maximum) / 1000.0)});
        }
        static_cast<void>(logger->Log(LogLevel::Info, "runtime-performance",
                                      "embedded performance probe snapshot", std::move(details)));
    } catch (...) {
    }
}

std::string DescribeCodeAddress(void *address) {
    if (!address)
        return "null";
    HMODULE module{};
    wchar_t path[MAX_PATH]{};
    std::ostringstream text;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(address), &module) &&
        GetModuleFileNameW(module, path, MAX_PATH)) {
        text << std::filesystem::path(path).filename().string() << "+0x" << std::hex
             << (static_cast<unsigned char *>(address) - reinterpret_cast<unsigned char *>(module));
        return text.str();
    }
    text << "0x" << std::hex << reinterpret_cast<std::uintptr_t>(address) << "(unmapped)";
    return text.str();
}
namespace {
struct RenderProgress {
    std::chrono::steady_clock::time_point last_check{std::chrono::steady_clock::now()};
    std::uint64_t presents{}, selected{}, frames{}, submissions{}, display{}, render_thread{};
    std::string_view previous;

    void Poll(EmbeddedState &state, std::chrono::steady_clock::time_point now) noexcept {
        if (!state.diagnostics.logger || now - last_check < std::chrono::seconds(2))
            return;
        std::uint64_t calls{}, chosen{}, drawn{}, commands{}, buffers{}, owned{};
        int vertices{};
        bool collapsed{}, hidden{};
        {
            // A diagnostic sample never delays Present or lifecycle cleanup.
            std::unique_lock lock(state.render_mutex, std::try_to_lock);
            if (!lock.owns_lock())
                return;
            last_check = now;
            const auto delta = [](const auto &counter, std::uint64_t &last) {
                const auto value = counter.load(std::memory_order_relaxed);
                return value - std::exchange(last, value);
            };
            calls = delta(state.present_calls, presents);
            chosen = delta(state.selected_presents, selected);
            drawn = delta(state.submitted_frames, frames);
            commands = delta(state.execute_hook_calls, submissions);
            buffers = delta(state.display_submissions, display);
            owned = delta(state.render_thread_submissions, render_thread);
            vertices = state.last_ui_vertices.load(std::memory_order_relaxed);
            collapsed = HostUiMenusCollapsed();
            hidden = HostUiAllHidden();
        }
        std::string_view status;
        if (drawn) {
            status = !vertices ? "empty UI draw data"
                     : calls   ? "drawing"
                               : "drawing on buffer submission";
        } else if (calls) {
            status = chosen ? "no overlay submissions" : "no selected swap chain";
        } else if (!commands) {
            status = "no graphics callbacks";
        } else if (!presents) {
            status = "waiting for first Present";
        } else if (!buffers) {
            status = "no display transitions";
        } else {
            status = owned ? "no matching Present" : "no display submissions on render thread";
        }
        if (status == previous)
            return;
        previous = status;
        try {
            LogDetails details;
            details.thread_domain = LogThreadDomain::Worker;
            details.event_id = "render.progress";
            details.fields = {
                {"presents", std::to_string(calls)},    {"selected", std::to_string(chosen)},
                {"frames", std::to_string(drawn)},      {"commands", std::to_string(commands)},
                {"display", std::to_string(buffers)},   {"render_thread", std::to_string(owned)},
                {"vertices", std::to_string(vertices)}, {"menu_collapsed", collapsed ? "1" : "0"},
                {"all_hidden", hidden ? "1" : "0"}};
            static_cast<void>(state.diagnostics.logger->Log(
                LogLevel::Info, "render", std::string(status), std::move(details)));
        } catch (...) {
        }
    }
};

bool VisibleProcessWindow() noexcept {
    bool found{};
    EnumWindows(
        [](HWND window, LPARAM param) -> BOOL {
            DWORD process{};
            GetWindowThreadProcessId(window, &process);
            RECT rect{};
            if (process == GetCurrentProcessId() && IsWindowVisible(window) &&
                GetClientRect(window, &rect) && rect.right - rect.left >= 640 &&
                rect.bottom - rect.top >= 360) {
                *reinterpret_cast<bool *>(param) = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&found));
    return found;
}
template <bool Proxy> auto Source() noexcept {
    return (Proxy ? g_proxy_dispatch : g_native_dispatch).load(std::memory_order_acquire);
}
template <bool Proxy>
HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain *chain, UINT interval, UINT flags) {
    const auto source = Source<Proxy>();
    if (!source || !source->present)
        return DXGI_ERROR_INVALID_CALL;
    const EmbeddedPresentScope scope(g_present_active);
    const bool requested = g_performance_diagnostics_enabled.load(std::memory_order_relaxed);
    const auto lease_started =
        requested ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    auto lease = source->hooks->AcquireCallback(source->ids[0]);
    if (!scope.Outermost())
        return source->present(chain, interval, flags);
    auto *state = lease ? g_state.load(std::memory_order_acquire) : nullptr;
    const bool sampled = requested && state && state->performance.Enabled();
    if (state) {
        state->present_calls.fetch_add(1, std::memory_order_relaxed);
        if constexpr (Proxy)
            state->proxy_present_calls.fetch_add(1, std::memory_order_relaxed);
        if (sampled)
            state->performance.ObservePresent();
    }
    const auto start =
        sampled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (state && state->backend) {
        try {
            state->backend->Render(*state, chain, flags);
        } catch (...) {
            ReportEmbeddedGate(*state, "render callback failed");
        }
    }
    const auto original =
        sampled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const HRESULT result = source->present(chain, interval, flags);
    const auto tail =
        sampled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (state && state->backend) {
        try {
            state->backend->HandlePresentResult(*state, chain, result);
        } catch (...) {
            ReportEmbeddedGate(*state, "present result callback failed");
        }
    }
    if (sampled) {
        state->performance.Record(EmbeddedPerformanceStage::PresentLease, start - lease_started);
        state->performance.Record(EmbeddedPerformanceStage::PresentRender, original - start);
        state->performance.Record(EmbeddedPerformanceStage::PresentOriginal, tail - original);
        state->performance.Record(EmbeddedPerformanceStage::PresentTail,
                                  std::chrono::steady_clock::now() - tail);
    }
    return result;
}
template <bool Proxy>
HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1 *chain, UINT interval, UINT flags,
                                       const DXGI_PRESENT_PARAMETERS *parameters) {
    const auto source = Source<Proxy>();
    if (!source || !source->present1)
        return DXGI_ERROR_INVALID_CALL;
    const EmbeddedPresentScope scope(g_present_active);
    const bool requested = g_performance_diagnostics_enabled.load(std::memory_order_relaxed);
    const auto lease_started =
        requested ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    auto lease = source->hooks->AcquireCallback(source->ids[1]);
    if (!scope.Outermost())
        return source->present1(chain, interval, flags, parameters);
    auto *state = lease ? g_state.load(std::memory_order_acquire) : nullptr;
    const bool sampled = requested && state && state->performance.Enabled();
    if (state) {
        state->present_calls.fetch_add(1, std::memory_order_relaxed);
        if constexpr (Proxy)
            state->proxy_present_calls.fetch_add(1, std::memory_order_relaxed);
        if (sampled)
            state->performance.ObservePresent();
    }
    const auto start =
        sampled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (state && state->backend) {
        try {
            state->backend->Render(*state, chain, flags);
        } catch (...) {
            ReportEmbeddedGate(*state, "render callback failed");
        }
    }
    const auto original =
        sampled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const HRESULT result = source->present1(chain, interval, flags, parameters);
    const auto tail =
        sampled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (state && state->backend) {
        try {
            state->backend->HandlePresentResult(*state, chain, result);
        } catch (...) {
            ReportEmbeddedGate(*state, "present result callback failed");
        }
    }
    if (sampled) {
        state->performance.Record(EmbeddedPerformanceStage::PresentLease, start - lease_started);
        state->performance.Record(EmbeddedPerformanceStage::PresentRender, original - start);
        state->performance.Record(EmbeddedPerformanceStage::PresentOriginal, tail - original);
        state->performance.Record(EmbeddedPerformanceStage::PresentTail,
                                  std::chrono::steady_clock::now() - tail);
    }
    return result;
}
template <bool Proxy, bool Version1>
HRESULT Resize(IDXGISwapChain *chain, UINT count, UINT width, UINT height, DXGI_FORMAT format,
               UINT flags, const UINT *nodes, IUnknown *const *queues) {
    const auto source = Source<Proxy>();
    if (!source)
        return DXGI_ERROR_INVALID_CALL;
    const auto started = std::chrono::steady_clock::now();
    const EmbeddedPresentScope scope(g_resize_active);
    auto lease = source->hooks->AcquireCallback(source->ids[Version1 ? 3 : 2]);
    auto *state = lease ? g_state.load(std::memory_order_acquire) : nullptr;
    const auto capture = state ? CaptureGeneration(*state) : 0;
    bool affected{};
    if (state && scope.Outermost() && state->backend) {
        try {
            affected = state->backend->BeforeResize(*state, chain, count, queues, Version1);
        } catch (...) {
            ReportEmbeddedGate(*state, "resize preparation failed");
        }
    }
    const HRESULT result = Version1 ? source->resize1(static_cast<IDXGISwapChain3 *>(chain), count,
                                                      width, height, format, flags, nodes, queues)
                                    : source->resize(chain, count, width, height, format, flags);
    if (state && scope.Outermost() && state->backend) {
        try {
            state->backend->AfterResize(*state, chain, affected, result);
        } catch (...) {
            ReportEmbeddedGate(*state, "resize completion failed");
        }
    }
    if (affected && state && state->diagnostics.resize) {
        try {
            state->diagnostics.resize(capture, GetCurrentThreadId(),
                                      std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - started),
                                      SUCCEEDED(result));
        } catch (...) {
        }
    }
    if (state && scope.Outermost() && state->backend)
        state->backend->FinishResizeEvidenceHandoff(*state, chain, affected && SUCCEEDED(result));
    return result;
}
template <bool Proxy>
HRESULT STDMETHODCALLTYPE HookResize(IDXGISwapChain *chain, UINT count, UINT width, UINT height,
                                     DXGI_FORMAT format, UINT flags) {
    return Resize<Proxy, false>(chain, count, width, height, format, flags, nullptr, nullptr);
}
template <bool Proxy>
HRESULT STDMETHODCALLTYPE HookResize1(IDXGISwapChain3 *chain, UINT count, UINT width, UINT height,
                                      DXGI_FORMAT format, UINT flags, const UINT *nodes,
                                      IUnknown *const *queues) {
    return Resize<Proxy, true>(chain, count, width, height, format, flags, nodes, queues);
}
} // namespace
bool InstallEmbeddedHook(EmbeddedState &state, void *target, void *detour, std::string_view label,
                         void **original, std::uint64_t *id) {
    if (!state.hooks || !target || !detour || !original)
        return false;
    HookCreateInfo info;
    if (!state.hooks->CreateHook(state.identity.hook_owner, 1, std::string(label), target, detour,
                                 &info, {9000, false}))
        return false;
    *original = reinterpret_cast<void *>(info.original);
    if (id)
        *id = info.id;
    state.hook_ids.push_back(info.id);
    g_hooks.store(state.hooks, std::memory_order_release);
    return true;
}
EmbeddedHookInstallResult InstallSwapChainHookSet(EmbeddedState &state, const HookTargets &targets,
                                                  SwapChainHookLabels labels, bool proxy) {
    if (!targets || !state.hooks)
        return EmbeddedHookInstallResult::RolledBack;
    auto source = std::make_shared<DispatchSource>();
    source->hooks = state.hooks;
    void *originals[4]{};
    const void *target_list[]{targets.present, targets.present1, targets.resize_buffers,
                              targets.resize_buffers1};
    const std::string_view names[]{labels.present, labels.present1, labels.resize_buffers,
                                   labels.resize_buffers1};
    void *native_detours[]{reinterpret_cast<void *>(&HookPresent<false>),
                           reinterpret_cast<void *>(&HookPresent1<false>),
                           reinterpret_cast<void *>(&HookResize<false>),
                           reinterpret_cast<void *>(&HookResize1<false>)};
    void *proxy_detours[]{
        reinterpret_cast<void *>(&HookPresent<true>), reinterpret_cast<void *>(&HookPresent1<true>),
        reinterpret_cast<void *>(&HookResize<true>), reinterpret_cast<void *>(&HookResize1<true>)};
    std::size_t created{};
    while (created < 4 &&
           InstallEmbeddedHook(state, const_cast<void *>(target_list[created]),
                               proxy ? proxy_detours[created] : native_detours[created],
                               names[created], &originals[created], &source->ids[created]))
        ++created;
    source->present = reinterpret_cast<PresentFn>(originals[0]);
    source->present1 = reinterpret_cast<Present1Fn>(originals[1]);
    source->resize = reinterpret_cast<ResizeBuffersFn>(originals[2]);
    source->resize1 = reinterpret_cast<ResizeBuffers1Fn>(originals[3]);
    auto &published = proxy ? g_proxy_dispatch : g_native_dispatch;
    // Publish even during failed rollback: a backend refuses module release while a hook remains.
    published.store(source, std::memory_order_release);
    if (created == 4 && state.hooks->EnableOwner(state.identity.hook_owner, 1))
        return EmbeddedHookInstallResult::Installed;
    bool removed = true;
    while (created) {
        const auto id = source->ids[--created];
        if (state.hooks->RemoveHook(id) != HookRemoveResult::Removed)
            removed = false;
        else
            std::erase(state.hook_ids, id);
    }
    if (removed)
        published.store({}, std::memory_order_release);
    return removed ? EmbeddedHookInstallResult::RolledBack : EmbeddedHookInstallResult::Stuck;
}
bool RemoveEmbeddedHooks(EmbeddedState &state, std::chrono::milliseconds timeout) noexcept {
    if (!state.hooks)
        return true;
    static_cast<void>(state.hooks->DisableOwner(state.identity.hook_owner, 1));
    if (!state.hooks->RemoveOwner(state.identity.hook_owner, 1, timeout))
        return false;
    state.hook_ids.clear();
    // Keep immutable originals available for a detour already entering its fallback.
    // A replacement install publishes the next generation after full removal.
    g_hooks.store({}, std::memory_order_release);
    return true;
}

void RunEmbeddedPlatform(const std::filesystem::path &root, PlatformHostConfig config,
                         std::stop_token stop_token, PlatformDiagnostics diagnostics,
                         std::shared_ptr<PluginManager> plugin_owner,
                         std::shared_ptr<IEmbeddedRenderer> backend,
                         EmbeddedHostExtension extension, RenderIdentity identity,
                         EmbeddedHostPolicy policy) {
    if (!plugin_owner || !backend)
        return;
    auto state_owner = std::make_unique<EmbeddedState>();
    auto &state = *state_owner;
    state.root = root;
    state.identity = std::move(identity);
    state.policy = policy;
    state.config = config;
    state.diagnostics = std::move(diagnostics);
    state.plugins = plugin_owner.get();
    state.plugin_owner = plugin_owner;
    state.plugins_loaded = true;
    state.backend = std::move(backend);
    state.overlay_frame = extension.overlay_frame;
    state.hooks = state.diagnostics.hook_manager
                      ? state.diagnostics.hook_manager
                      : std::make_shared<HookManager>(CreateMinHookBackend());
    state.diagnostics.hook_manager = state.hooks;
    if (!state.diagnostics.hooks)
        state.diagnostics.hooks = [hooks = state.hooks] { return hooks->Snapshot(); };
    // Worker owns all disk-backed inputs; the render generation consumes immutable snapshots.
    PrepareImGuiWin32Dependencies(!policy.polling_interest_input);
    static_cast<void>(PreparePlatformUiFontSources(root));
    ReliableStorage storage(root.native());
    const auto ini = storage.Read(state.identity.imgui_ini_file, 1024U * 1024U);
    std::shared_ptr<const std::string> persisted_ini;
    if (ini && !ini.bytes.empty()) {
        persisted_ini = std::make_shared<const std::string>(
            reinterpret_cast<const char *>(ini.bytes.data()), ini.bytes.size());
        state.imgui_ini_snapshot.store(persisted_ini);
    }
    const auto persist = [&]() noexcept {
        bool preferences_saved = true;
        try {
            const auto snapshot = state.imgui_ini_snapshot.load(std::memory_order_acquire);
            if (snapshot && snapshot != persisted_ini) {
                if (storage.WriteAtomic(
                        state.identity.imgui_ini_file,
                        std::as_bytes(std::span(snapshot->data(), snapshot->size()))))
                    persisted_ini = snapshot;
                else
                    preferences_saved = false;
            }
            std::vector<std::string> messages;
            {
                std::scoped_lock lock(state.diagnostic_mutex);
                messages.swap(state.pending_diagnostics);
            }
            if (!messages.empty()) {
                std::ofstream output(root / state.identity.platform_log_file, std::ios::app);
                for (const auto &message : messages)
                    output << "pid=" << GetCurrentProcessId() << ' ' << message << '\n';
            }
        } catch (...) {
            preferences_saved = false;
        }
        return preferences_saved;
    };
    state.diagnostics.performance_probe =
        [&performance = state.performance](PlatformUiPerformanceStage stage,
                                           std::chrono::steady_clock::duration elapsed) noexcept {
            constexpr auto first =
                static_cast<unsigned>(EmbeddedPerformanceStage::PlatformUiSubmissionLockWait);
            const auto index = static_cast<unsigned>(stage);
            if (index < static_cast<unsigned>(PlatformUiPerformanceStage::Count))
                performance.Record(static_cast<EmbeddedPerformanceStage>(first + index), elapsed);
        };
    state.diagnostics.performance_probe_enabled = [&performance = state.performance] {
        return performance.Enabled();
    };
    bool enabled{};
    if (const auto settings = ReadPlatformSettings(state.diagnostics.settings_snapshot);
        settings && settings->ready) {
        enabled = settings->values.advanced_detailed_performance_diagnostics;
        state.settings_keys = {settings->values.input_menu_toggle, settings->values.input_hide_all_toggle};
    }
    {
        const auto keys = state.CurrentMenuKeys();
        std::ostringstream configuration;
        configuration << "embedded=1 visible=" << (config.platform_visible ? 1 : 0)
                      << " toggleKey=" << keys.toggle << " hideAllKey=" << keys.hide_all
                      << " configToggleKey=" << config.platform_toggle_key
                      << " hotkeySource=" << (state.settings_keys ? "settings" : "config");
        ReportEmbeddedGate(state, "configuration", configuration.str(), "embedded overlay: ");
    }
    const auto upstream = state.diagnostics.settings_apply;
    if (upstream)
        state.diagnostics.settings_apply = [upstream, performance = &state.performance,
                                            weak = std::weak_ptr<PluginManager>(plugin_owner)](
                                               const PlatformSettingsApplyRequest &request) {
            auto result = upstream(request);
            if (result.Applied()) {
                const bool value = result.snapshot.values.advanced_detailed_performance_diagnostics;
                performance->SetEnabled(value);
                if (auto plugins = weak.lock())
                    plugins->SetPerformanceDiagnosticsEnabled(value);
            }
            return result;
        };
    const auto tick_enabled = std::make_shared<std::atomic_bool>(true);
    EmbeddedState *expected{};
    if (!g_state.compare_exchange_strong(expected, &state, std::memory_order_acq_rel))
        return;
    // A rejected second host must not change the active menu or diagnostics.
    state.performance.SetEnabled(enabled);
    state.plugins->SetPerformanceDiagnosticsEnabled(enabled);
    SetHostUiMenusCollapsed(!config.platform_visible);
    bool tick_bound{};
    const auto quarantine = [&]() noexcept {
        state.quarantined_plugin_owner = plugin_owner;
        g_quarantined_state.store(state_owner.release(), std::memory_order_release);
        persist();
    };
    const auto cleanup = [&]() noexcept {
        try {
            state.performance.SetEnabled(false);
            plugin_owner->SetPerformanceDiagnosticsEnabled(false);
            tick_enabled->store(false, std::memory_order_release);
            bool drained = true;
            if (tick_bound) {
                try {
                    drained = state.diagnostics.game_tick_source.clear_callback(std::chrono::seconds(5));
                } catch (...) {
                    drained = false;
                }
            }
            // Prepare can allocate resources before failing. Give the extension
            // its shutdown opportunity even if the clock could not be drained.
            if (extension.stop) {
                try {
                    const bool stopped = extension.stop(std::chrono::seconds(5));
                    drained = drained && stopped;
                } catch (...) {
                    drained = false;
                }
            }
            if (!drained) {
                static_cast<void>(state.hooks->DisableOwner(state.identity.hook_owner, 1));
                ReportEmbeddedGate(state, "game callback shutdown failed or timed out");
                quarantine();
                return;
            }
            if (!RemoveEmbeddedHooks(state, std::chrono::seconds(5))) {
                ReportEmbeddedGate(state, "hook shutdown deadline exceeded");
                quarantine();
                return;
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            bool released{};
            do {
                released = ReleaseWorkerGraphics(state, RendererLifecycle::Stopping, false);
                if (!released)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (!released && std::chrono::steady_clock::now() < deadline);
            if (!released && !ReleaseWorkerGraphics(state, RendererLifecycle::Stopping, true)) {
                ReportEmbeddedGate(state,
                                   "UI shutdown deadline exceeded; retaining graphics generation");
                quarantine();
                return;
            }
            state.backend->ReleaseHookResources(state);
            {
                std::scoped_lock lock(*state.plugin_mutex);
                // ReleaseWorkerGraphics already withdrew the UI under the plugin gate.
                state.plugins_loaded = false;
            }
            plugin_owner->PersistUiWindowState();
            if (!persist() && state.diagnostics.logger) {
                LogDetails details;
                details.thread_domain = LogThreadDomain::Worker;
                details.event_id = "render.preferences_save_failed";
                static_cast<void>(state.diagnostics.logger->Log(
                    LogLevel::Error, "render",
                    "Could not persist the final ImGui window preferences", std::move(details)));
            }
            state.renderer = RendererLifecycle::Stopped;
            auto *current = &state;
            static_cast<void>(
                g_state.compare_exchange_strong(current, nullptr, std::memory_order_acq_rel));
        } catch (...) {
            quarantine();
        }
    };
    try {
        if (extension.prepare)
            extension.prepare();
        if (state.diagnostics.game_tick_source) {
            tick_bound = true;
            state.diagnostics.game_tick_source.set_callback([&state, plugin_owner, tick_enabled,
                                                             game_tick = extension.game_tick](
                                                                double delta) {
                if (!tick_enabled->load(std::memory_order_acquire))
                    return;
                state.game_tick_calls.fetch_add(1, std::memory_order_relaxed);
                const bool sampled = state.performance.SampleGameTick();
                const auto begin = sampled ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
                if (state.diagnostics.game_pump)
                    static_cast<void>(state.diagnostics.game_pump());
                const auto locking = sampled ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
                std::unique_lock lock(*state.plugin_mutex, std::try_to_lock);
                if (!lock.owns_lock())
                    return;
                const auto updating = sampled ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point{};
                if (!tick_enabled->load(std::memory_order_relaxed))
                    return;
                plugin_owner->GameUpdate(delta);
                const auto extending = sampled ? std::chrono::steady_clock::now()
                                               : std::chrono::steady_clock::time_point{};
                if (game_tick)
                    game_tick(delta);
                if (sampled) {
                    const auto end = std::chrono::steady_clock::now();
                    state.performance.Record(EmbeddedPerformanceStage::GamePump, locking - begin);
                    state.performance.Record(EmbeddedPerformanceStage::GamePluginLockWait,
                                             updating - locking);
                    state.performance.Record(EmbeddedPerformanceStage::GamePluginUpdate,
                                             extending - updating);
                    state.performance.Record(EmbeddedPerformanceStage::GameExtension,
                                             end - extending);
                    state.performance.Record(EmbeddedPerformanceStage::GameTotal, end - begin);
                }
            });
        }
        BindEmbeddedLifecycleInvoker(state);
        EmbeddedUiSession ui_session;
        if (!ui_session.Prepare(*state.plugins, state.diagnostics, plugin_owner)) {
            cleanup();
            return;
        }
        state.platform_ui_prepared = true;
        while (state.policy.wait_for_visible_process_window && !stop_token.stop_requested() &&
               !VisibleProcessWindow())
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        // Rasterization and renderer startup are independent. A frame arriving
        // during either operation must be able to present without waiting for UI.
        const auto prepare_fonts = [&state] {
            try {
                PrepareHostFontAtlas(state);
            } catch (...) {
                ReportEmbeddedGate(state, "font atlas preparation failed");
            }
        };
        bool started{};
        if (!stop_token.stop_requested()) {
            state.preparing_fonts.store(true, std::memory_order_release);
            std::jthread raster(prepare_fonts);
            started = state.backend->InstallHooks(state);
        } // Join before publishing the atlas, including on failure or shutdown.
        if (!started || stop_token.stop_requested()) {
            cleanup();
            return;
        }
        state.preparing_fonts.store(false, std::memory_order_release);
        auto last_retry = std::chrono::steady_clock::time_point{}, last_extension = last_retry;
        auto last_progress_poll = last_retry;
        RenderProgress progress;
        bool retry_active = true;
        while (!stop_token.stop_requested()) {
            const bool sampled = state.performance.Enabled();
            const auto begin = std::chrono::steady_clock::now();
            if (state.graphics_retirement_requested.load(std::memory_order_acquire) &&
                ReleaseWorkerGraphics(state, state.graphics_retirement_state.load(), false)) {
                if (ui_session.Prepare(*state.plugins, state.diagnostics, plugin_owner)) {
                    state.platform_ui_prepared = true;
                    // A missing or unusable cached raster needs a fresh build
                    // on Worker before reopening the presentation gate.
                    if (!state.prepared_fonts) prepare_fonts();
                    state.graphics_retirement_requested.store(false, std::memory_order_release);
                }
            }
            if (!plugin_owner->PluginLoadStepInProgress() &&
                plugin_owner->HasPendingMaintenance()) {
                plugin_owner->RunLifecycleOperation(*state.plugin_mutex, [&] {
                    const auto start = std::chrono::steady_clock::now();
                    const auto timing = plugin_owner->MaintenancePluginState();
                    if (sampled) {
                        state.performance.Record(EmbeddedPerformanceStage::WorkerPluginLockWait,
                                                 start - begin);
                        state.performance.Record(EmbeddedPerformanceStage::WorkerRetryServices,
                                                 timing.retry_waiting_for_services);
                        state.performance.Record(EmbeddedPerformanceStage::WorkerPollChanges,
                                                 timing.poll_for_changes);
                        state.performance.Record(EmbeddedPerformanceStage::WorkerPluginMaintenance,
                                                 std::chrono::steady_clock::now() - start);
                    }
                });
            }
            const auto now = std::chrono::steady_clock::now();
            if (retry_active && state.diagnostics.retry_profile_hooks &&
                (last_retry == std::chrono::steady_clock::time_point{} ||
                 now - last_retry >= std::chrono::seconds(1))) {
                last_retry = now;
                if (state.diagnostics.retry_profile_hooks())
                    retry_active = false;
            }
            if (state.policy.progress_diagnostics &&
                (last_progress_poll == std::chrono::steady_clock::time_point{} ||
                 now - last_progress_poll >= std::chrono::milliseconds(250))) {
                last_progress_poll = now;
                progress.Poll(state, now);
            }
            FlushPlatformUiActions();
            state.backend->WorkerTick(state);
            if (extension.worker_tick &&
                (last_extension == std::chrono::steady_clock::time_point{} ||
                 now - last_extension >= std::chrono::milliseconds(250))) {
                last_extension = now;
                extension.worker_tick(std::chrono::duration_cast<std::chrono::seconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
            }
            if (sampled)
                state.performance.RecordMaintenance(std::chrono::steady_clock::now() - begin);
            state.performance.Publish(state.diagnostics.logger);
            const auto saving = std::chrono::steady_clock::now();
            plugin_owner->PersistUiWindowState();
            persist();
            if (sampled)
                state.performance.RecordPersistence(std::chrono::steady_clock::now() - saving);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    } catch (...) {
        ReportEmbeddedGate(state, "embedded worker failed");
    }
    cleanup();
}
bool EmbeddedState::Quarantined() const noexcept {
    return g_quarantined_state.load(std::memory_order_acquire) == this;
}
bool PlatformHostQuarantined(const PluginManager *owner) noexcept {
    if (PlatformUiQuarantined(owner) || StandaloneHostQuarantined(owner))
        return true;
    const auto *state = g_quarantined_state.load(std::memory_order_acquire);
    return state && (!owner || state->quarantined_plugin_owner.get() == owner);
}
} // namespace render
ABC_NAMESPACE_END
