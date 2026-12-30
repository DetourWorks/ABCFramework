#pragma once

#include <abc/brand_config.hpp>
#include <abc/brand_abi_aliases.hpp>
#include <abc/hook_manager.hpp>
#include <abc/input_service.hpp>
#include <abc/platform_host.hpp>
#include <abc/platform_ui_input_policy.hpp>
#include <abc/plugin_manager.hpp>
#include <abc/structured_logger.hpp>
#include <abc/ui_service_registry.hpp>

#include <Windows.h>
#include <dxgi1_4.h>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

struct ImGuiContext;
struct ImFontAtlas;
struct ImDrawData;

ABC_NAMESPACE_BEGIN
namespace render {

enum class RendererLifecycle : std::uint8_t {
    Cold,
    Discovering,
    Ready,
    WaitingForQueue,
    ResizePending,
    DeviceLost,
    Stopping,
    Stopped,
};
enum class EmbeddedRenderApi : std::uint8_t {
    None,
    D3D12,
    D3D11
};
enum class EmbeddedPerformanceStage : std::uint8_t {
    PresentInterval,
    PresentLease,
    PresentRender,
    PresentOriginal,
    PresentTail,
    ExecuteLease,
    ExecuteCapture,
    ExecuteOriginal,
    RenderLockWait,
    RenderSetup,
    RenderFenceWait,
    RenderFrameReset,
    RenderUi,
    RenderPrepareLockWait,
    RenderPrepareLocked,
    RenderFrameBegin,
    RenderDrawLockWait,
    RenderInput,
    RenderPlatformUi,
    RenderPluginDraw,
    RenderCapture,
    RenderFinalize,
    RenderCommands,
    RenderSubmit,
    RenderTotal,
    GamePump,
    GamePluginLockWait,
    GamePluginUpdate,
    GameExtension,
    GameTotal,
    GameTickInterval,
    WorkerPluginLockWait,
    WorkerPluginMaintenance,
    WorkerRetryServices,
    WorkerPollChanges,
    WorkerMaintenance,
    WorkerPersist,
    PlatformUiSubmissionLockWait,
    PlatformUiOperationLockWait,
    PlatformUiWindowState,
    PlatformUiRefreshCatalog,
    PlatformUiRuntimePlugins,
    PlatformUiBuildSnapshot,
    PlatformUiRepositorySnapshot,
    PlatformUiServiceGraphSnapshot,
    PlatformUiAdapterServicesSnapshot,
    PlatformUiCompatibilitySnapshot,
    PlatformUiModelPublish,
    PlatformUiSettingsRefresh,
    PlatformUiRefreshTotal,
    PlatformUiFrameSetup,
    PlatformUiManagementShell,
    PlatformUiPopups,
    PlatformUiWindowPersist,
    Count,
};
struct EmbeddedPerformanceBucket {
    std::atomic_uint64_t samples{}, total_nanoseconds{}, maximum_nanoseconds{};
    std::atomic_uint64_t window_samples{}, window_total_nanoseconds{}, window_maximum_nanoseconds{};
};
class EmbeddedPerformanceProbe final {
  public:
    void SetEnabled(bool) noexcept;
    [[nodiscard]] bool Enabled() const noexcept;
    void ObservePresent() noexcept;
    void ObserveExecute() noexcept;
    [[nodiscard]] bool SampleRender() noexcept;
    [[nodiscard]] bool SampleGameTick() noexcept;
    void Record(EmbeddedPerformanceStage, std::chrono::steady_clock::duration) noexcept;
    void RecordMaintenance(std::chrono::steady_clock::duration) noexcept;
    void RecordPersistence(std::chrono::steady_clock::duration) noexcept;
    void Publish(const std::shared_ptr<StructuredLogger> &) noexcept;

  private:
    std::array<EmbeddedPerformanceBucket, static_cast<std::size_t>(EmbeddedPerformanceStage::Count)>
        buckets_;
    std::atomic_uint64_t present_calls_{}, execute_calls_{}, render_calls_{}, game_tick_calls_{};
    std::atomic_uint64_t maintenance_calls_{}, persistence_calls_{};
    std::atomic_uint64_t present_gap_over_25ms_{}, present_gap_over_50ms_{};
    std::atomic_int64_t last_present_nanoseconds_{}, last_game_tick_nanoseconds_{};
    std::atomic_bool enabled_{}, reset_requested_{};
    std::chrono::steady_clock::time_point last_publish_{};
};
class PerformanceTimer final {
  public:
    PerformanceTimer(EmbeddedPerformanceProbe &, EmbeddedPerformanceStage, bool) noexcept;
    ~PerformanceTimer();
    void Stop() noexcept;

  private:
    EmbeddedPerformanceProbe *performance_{};
    EmbeddedPerformanceStage stage_{};
    std::chrono::steady_clock::time_point started_{};
};

struct RenderIdentity {
    std::wstring platform_log_file;
    std::wstring imgui_ini_file;
    std::wstring ime_message;
    std::wstring discovery_window_class;
    std::string hook_owner;
    std::string game_extension_metric;
};
[[nodiscard]] RenderIdentity DefaultRenderIdentity();
struct EmbeddedHostPolicy {
    bool use_ime{true};
    bool polling_interest_input{};
    bool skip_hidden_ui{};
    bool poll_imgui_input_every_frame{};
    bool wait_for_visible_process_window{};
    bool progress_diagnostics{};
};
[[nodiscard]] EmbeddedHostPolicy DefaultEmbeddedHostPolicy() noexcept;

struct EmbeddedInputMailbox {
    std::mutex mutex;
    PlatformMenuHotkey menu_hotkey, hide_all_hotkey;
    InputFrameState frame;
    float last_published_mouse_x{}, last_published_mouse_y{};
    std::int64_t pending_wheel_delta{};
    bool mouse_position_published{}, reset_pending{}, last_foreground{};
    ULONGLONG last_full_async_reconcile_ms{};
    InputResetReason reset_reason{InputResetReason::None};
};
class EmbeddedImeContext;
class IEmbeddedRenderer;
struct EmbeddedState {
    std::filesystem::path root;
    RenderIdentity identity;
    EmbeddedHostPolicy policy;
    PlatformHostConfig config;
    // Like the standalone window, retain the last published bindings when the
    // store is temporarily unavailable. Only the renderer updates them after startup.
    struct MenuKeys { unsigned toggle, hide_all; };
    std::optional<MenuKeys> settings_keys;
    [[nodiscard]] MenuKeys CurrentMenuKeys() const noexcept {
        return settings_keys.value_or(MenuKeys{config.platform_toggle_key, config.platform_hide_all_key});
    }
    PlatformDiagnostics diagnostics;
    EmbeddedPerformanceProbe performance;
    PluginManager *plugins{};
    std::weak_ptr<PluginManager> plugin_owner;
    std::shared_ptr<PluginManager> quarantined_plugin_owner;
    std::mutex render_mutex;
    std::shared_ptr<std::mutex> plugin_mutex{std::make_shared<std::mutex>()};
    HWND window{};
    std::atomic_bool preparing_fonts{};
    std::shared_ptr<ImFontAtlas> prepared_fonts;
    // A batch can outlive its device generation. It only owns immutable
    // inputs and independent graphics resources, never plugin callbacks.
    std::future<void> font_raster;
    std::future<void> font_retirement;
    ImGuiContext *imgui_context{};
    WNDPROC original_window_proc{};
    std::unique_ptr<EmbeddedImeContext> ime;
    unsigned long input_install_error{};
    bool input_installed{};
    std::array<std::atomic_bool, kInputKeyCount> consumed_game_keys{};
    HWND previous_capture{};
    RECT previous_cursor_clip{};
    bool cursor_clip_saved{}, menu_cursor_active{}, win32_initialized{};
    bool platform_ui_prepared{}, platform_ui_initialized{}, plugin_ui_device_active{},
        lifecycle_invoker_bound{}, plugins_loaded{};
    bool completed_ui_frame{};
    std::atomic_bool imgui_frame_skipped{};
    std::atomic<RendererLifecycle> renderer{RendererLifecycle::Cold};
    std::atomic<EmbeddedRenderApi> render_api{EmbeddedRenderApi::None};
    std::uint64_t selected_area{};
    UiServiceRegistry ui_services;
    EmbeddedInputMailbox input_mailbox;
    std::atomic<std::shared_ptr<const std::string>> imgui_ini_snapshot;
    std::mutex diagnostic_mutex;
    std::vector<std::string> pending_diagnostics;
    std::set<std::string> reported_gates;
    std::shared_ptr<HookManager> hooks;
    std::vector<std::uint64_t> hook_ids;
    std::shared_ptr<IEmbeddedRenderer> backend;
    std::atomic_uint64_t present_calls{}, selected_presents{}, submitted_frames{};
    std::atomic_uint64_t display_submissions{}, render_thread_submissions{}, execute_hook_calls{},
        execute_direct_queues{};
    std::atomic_uint32_t observed_queue_types{};
    std::atomic_int last_ui_vertices{};
    std::atomic_uint64_t proxy_present_calls{}, game_tick_calls{};
    std::atomic_bool graphics_retirement_requested{};
    std::atomic<RendererLifecycle> graphics_retirement_state{RendererLifecycle::Cold};
    bool worker_graphics_cleanup{};
    bool worker_ui_drain_ready{};
    std::function<void(ImGuiContext *)> overlay_frame;
    EmbeddedState();
    ~EmbeddedState();
    [[nodiscard]] bool Quarantined() const noexcept;
};

using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain1 *, UINT, UINT,
                                                const DXGI_PRESENT_PARAMETERS *);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT, UINT,
                                                     DXGI_FORMAT, UINT);
using ResizeBuffers1Fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain3 *, UINT, UINT, UINT,
                                                      DXGI_FORMAT, UINT, const UINT *,
                                                      IUnknown *const *);
struct HookTargets {
    void *resource_barrier{};
    void *enhanced_barrier{};
    void *reset_command_list{};
    void *create_swap_chain{};
    void *create_swap_chain_for_hwnd{};
    void *create_swap_chain_for_core_window{};
    void *execute_command_lists{};
    void *present{};
    void *present1{};
    void *resize_buffers{};
    void *resize_buffers1{};
    [[nodiscard]] explicit operator bool() const noexcept {
        return present && present1 && resize_buffers && resize_buffers1;
    }
};
enum class EmbeddedHookInstallResult {
    Installed,
    RolledBack,
    Stuck
};
struct SwapChainHookLabels {
    std::string_view present{"present"}, present1{"present1"};
    std::string_view resize_buffers{"resize-buffers"}, resize_buffers1{"resize-buffers1"};
};
[[nodiscard]] EmbeddedHookInstallResult InstallSwapChainHookSet(EmbeddedState &,
                                                                const HookTargets &,
                                                                SwapChainHookLabels = {},
                                                                bool proxy = false);
[[nodiscard]] bool InstallEmbeddedHook(EmbeddedState &, void *target, void *detour,
                                       std::string_view label, void **original,
                                       std::uint64_t *id = nullptr);
[[nodiscard]] bool RemoveEmbeddedHooks(EmbeddedState &, std::chrono::milliseconds) noexcept;
[[nodiscard]] HookManager::CallbackLease AcquireRendererHookLease(std::uint64_t) noexcept;
extern std::atomic<EmbeddedState *> g_state;
[[nodiscard]] bool InPresentCallback() noexcept;

class IEmbeddedRenderer {
  public:
    virtual ~IEmbeddedRenderer() = default;
    [[nodiscard]] virtual void *Data(EmbeddedRenderApi) noexcept = 0;
    virtual void AppendRenderEventFields(LogDetails &) const {}
    [[nodiscard]] virtual bool InstallHooks(EmbeddedState &) = 0;
    virtual void WorkerTick(EmbeddedState &) {}
    virtual void ReleaseHookResources(EmbeddedState &) noexcept {}
    // Called with render_mutex held. The backend owns the source reference
    // and knows whether its forwarding interfaces can share a buffer provider.
    [[nodiscard]] virtual bool IsCurrentSource(IDXGISwapChain *) const noexcept { return false; }
    virtual void Render(EmbeddedState &, IDXGISwapChain *, UINT, void *submission = nullptr,
                        std::uintptr_t presented_buffer = 0) = 0;
    [[nodiscard]] virtual bool BeforeResize(EmbeddedState &, IDXGISwapChain *, UINT,
                                            IUnknown *const *, bool) = 0;
    virtual void AfterResize(EmbeddedState &, IDXGISwapChain *, bool affected, HRESULT) = 0;
    virtual void FinishResizeEvidenceHandoff(EmbeddedState &, IDXGISwapChain *, bool) noexcept {}
    virtual void HandlePresentResult(EmbeddedState &, IDXGISwapChain *, HRESULT) = 0;
    [[nodiscard]] virtual bool ReleaseGraphics(EmbeddedState &, RendererLifecycle,
                                               bool force = false) = 0;
    [[nodiscard]] virtual bool GraphicsActive(const EmbeddedState &) const noexcept = 0;
    virtual void NewFrame(EmbeddedState &) = 0;
    virtual void PrepareDrawData(EmbeddedState &, ImDrawData *) {}
    [[nodiscard]] virtual bool IsProxySwapChain(IDXGISwapChain *) const noexcept {
        return false;
    }
};
[[nodiscard]] std::shared_ptr<IEmbeddedRenderer> CreateAutomaticEmbeddedRenderer(
    std::shared_ptr<IEmbeddedRenderer> dx11, std::shared_ptr<IEmbeddedRenderer> dx12);
struct EmbeddedUiFrameResult {
    ImDrawData *draw_data{};
    bool completed{}, skipped{}, input_published{};
};
void PrepareHostFontAtlas(EmbeddedState &);
[[nodiscard]] bool InitializeHostImGui(EmbeddedState &);
void BindEmbeddedLifecycleInvoker(EmbeddedState &);
[[nodiscard]] bool CompleteGraphicsInitialization(EmbeddedState &,
                                                  std::shared_ptr<UiResourceRenderBackend>);
// Worker-only two-phase retirement. The request gate stays set until its caller
// prepares the next UI owner. No lifecycle/window drain runs under render_mutex.
[[nodiscard]] bool ReleaseWorkerGraphics(EmbeddedState &, RendererLifecycle, bool force = false);
[[nodiscard]] bool RetireHostUi(EmbeddedState &, bool force = false);
void ShutdownHostImGui(EmbeddedState &) noexcept;
[[nodiscard]] EmbeddedUiFrameResult DrawHostFrame(EmbeddedState &, bool sampled,
                                                  std::uint64_t capture_generation = 0,
                                                  bool probing = false);
void UpdateMenuCursor(EmbeddedState &, bool);
void UpdateOutputArea(EmbeddedState &);
void SynchronizeHostFontScale(EmbeddedState &) noexcept;
void CaptureImGuiSettings(EmbeddedState &) noexcept;
[[nodiscard]] std::uint64_t CaptureGeneration(const EmbeddedState &) noexcept;
void NotifyRenderThread(const EmbeddedState &, std::uint64_t) noexcept;
void ReportEmbeddedGate(const EmbeddedState &, const char *, const std::string &detail = {},
                        const char *prefix = "embedded overlay unavailable: ") noexcept;
void ReportRenderEvent(const EmbeddedState &, const char *, const char *, HRESULT = S_OK) noexcept;
[[nodiscard]] std::uint64_t ValidateOutputWindow(const EmbeddedState &, HWND);
[[nodiscard]] std::string DescribeSwapChainApi(IDXGISwapChain *);
[[nodiscard]] std::string DescribeCodeAddress(void *);
[[nodiscard]] bool InstallEmbeddedInput(EmbeddedState &) noexcept;
[[nodiscard]] bool RestoreEmbeddedInput(EmbeddedState &) noexcept;
void SuspendEmbeddedInput(EmbeddedState &);
void RecordEmbeddedInputMessage(EmbeddedState &, UINT, WPARAM, LPARAM) noexcept;
struct EmbeddedMenuHotkeyActions {
    bool toggle_menu{}, toggle_hide_all{};
};
[[nodiscard]] EmbeddedMenuHotkeyActions ConsumeEmbeddedMenuHotkeys(EmbeddedState &, unsigned,
                                                                   unsigned, bool);
[[nodiscard]] bool PublishEmbeddedInputFrame(EmbeddedState &) noexcept;
void PublishEmbeddedUiCapture(EmbeddedState &) noexcept;
void FeedPolledInput(const EmbeddedState &) noexcept;

struct EmbeddedHostExtension {
    std::function<void()> prepare;
    std::function<void(ImGuiContext *)> overlay_frame;
    std::function<void(double)> game_tick;
    std::function<bool(std::chrono::milliseconds)> stop;
    std::function<void(std::int64_t)> worker_tick;
};
void RunEmbeddedPlatform(const std::filesystem::path &, PlatformHostConfig, std::stop_token,
                         PlatformDiagnostics, std::shared_ptr<PluginManager>,
                         std::shared_ptr<IEmbeddedRenderer>, EmbeddedHostExtension = {},
                         RenderIdentity = DefaultRenderIdentity(),
                         EmbeddedHostPolicy = DefaultEmbeddedHostPolicy());
[[nodiscard]] bool PlatformHostQuarantined(const PluginManager *owner = nullptr) noexcept;

template <class T> void Release(T *&value) noexcept {
    if (value) {
        value->Release();
        value = nullptr;
    }
}
[[nodiscard]] inline bool SameComObject(IUnknown *left, IUnknown *right) noexcept {
    if (left == right)
        return true;
    if (!left || !right)
        return false;
    IUnknown *a{};
    IUnknown *b{};
    const bool queried = SUCCEEDED(left->QueryInterface(IID_PPV_ARGS(&a))) &&
                         SUCCEEDED(right->QueryInterface(IID_PPV_ARGS(&b)));
    const bool equal = queried && a == b;
    Release(a);
    Release(b);
    return equal;
}
[[nodiscard]] inline bool HasRenderer(RendererLifecycle lifecycle) noexcept {
    return lifecycle == RendererLifecycle::Ready || lifecycle == RendererLifecycle::WaitingForQueue;
}
} // namespace render
ABC_NAMESPACE_END
