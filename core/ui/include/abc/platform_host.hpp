#pragma once

#include <abc/structured_logger.hpp>
#include <abc/brand_abi_aliases.hpp>
#include <abc/platform_host_page_provider.hpp>
#include <abc/platform_notice.hpp>
#include <abc/plugin_manager.hpp>


#include <abc/pattern_service.hpp>
#include <abc/hook_manager.hpp>
#include <abc/i18n.hpp>
#include <abc/platform_ui_model.hpp>
#include <abc/platform_settings.hpp>
#include <abc/repository_coordinator.hpp>

#include <abc/service_graph.hpp>


#include <filesystem>
#include <array>
#include <functional>
#include <cstdint>
#include <chrono>
#include <string>
#include <vector>
#include <memory>
#include <stop_token>
#include <optional>


ABC_NAMESPACE_BEGIN


enum class PlatformUiPerformanceStage : std::uint8_t {
    SubmissionLockWait,
    OperationLockWait,
    WindowState,
    RefreshCatalog,
    RuntimePlugins,
    BuildSnapshot,
    RepositorySnapshot,
    ServiceGraphSnapshot,
    AdapterServicesSnapshot,
    EngineCompatibilitySnapshot,
#ifdef ABC_COMPATIBILITY_STAGE_ALIAS
    ABC_COMPATIBILITY_STAGE_ALIAS = EngineCompatibilitySnapshot,
#endif
    ModelPublish,
    SettingsRefresh,
    RefreshTotal,
    FrameSetup,
    ManagementShell,
    Popups,
    WindowPersist,
    Count,
};

enum class PlatformHostNoticeBehavior : std::uint8_t { PersistentAcceptance, SessionAcceptance };
enum class PlatformPerformanceSort : std::uint8_t { P95, MillisecondsPerSecond };
struct PlatformHostFeatures {
    PlatformPerformanceSort initial_performance_sort{PlatformPerformanceSort::P95};
    PlatformHostNoticeBehavior notice_behavior{
#if ABC_UI_NOTICE_PERSIST_SCROLL
        PlatformHostNoticeBehavior::SessionAcceptance
#else
        PlatformHostNoticeBehavior::PersistentAcceptance
#endif
    };
    bool fill_standalone_client{};
    bool adaptive_notice_colors{};
    bool opaque_management_canvas{};
    bool reserve_floating_controls_space{};
    bool card_shadows{true};
    bool defer_hidden_snapshots{};
    bool plugin_window_occlusion{false};
    bool draw_persistent_plugins_when_hidden{};
    bool standalone_plugin_resources{};
};
struct PlatformHostConfig {
    bool platform_visible{true};
    unsigned platform_toggle_key{VK_INSERT};
    unsigned platform_hide_all_key{VK_DELETE};
    bool platform_attach_to_process_window{};
};

struct PlatformDiagnostics {
    std::shared_ptr<abc::HookManager> hook_manager;
    std::shared_ptr<const abc::Translator> translator;
    std::string runtime_version{abi::kSDK_VERSION_STRING};
    std::filesystem::path runtime_root;
    std::filesystem::path log_file;
    bool standalone_window{};
    PlatformHostFeatures features;
    NoticeSourceConfig notice_source;
    std::span<const std::uint8_t> logo_bytes;
    std::function<abc::ServiceGraphSnapshot()> service_graph;
    std::function<std::string()> profile_json;
    std::shared_ptr<IPlatformHostPageProvider> page_provider;
    PlatformHostGameTickSource game_tick_source;
    std::function<std::vector<abc::HookRecordView>()> hooks;
    // Driven by the platform worker: retries a game tick hook that failed during runtime
    // startup and republishes the framework services once it comes up. Returns true when the
    // retry is settled, which lets the worker drop the callback and stop polling.
    std::function<bool()> retry_profile_hooks;
    std::function<abc::RepositoryCoordinatorSnapshot()> repository_snapshot;
    std::function<abc::RepositoryOperationSubmission()> repository_refresh;
    std::function<abc::RepositoryOperationSubmission(
        std::string_view plugin_id, std::string_view version)> repository_install;
    std::function<abc::RepositoryOperationSubmission(
        std::string_view plugin_id)> repository_uninstall;
    std::function<abc::PluginRepositoryConfig()> repository_config;
    std::function<abc::RepositoryOperationSubmission(
        const abc::PluginRepositoryConfig&)> repository_configure;
    std::function<abc::PlatformSettingsSnapshot()> settings_snapshot;
    std::function<abc::PlatformSettingsApplyResult(
        const abc::PlatformSettingsApplyRequest&)> settings_apply;
    std::function<bool(std::string_view route)> settings_record_route;
    // Product policy selects persistent acceptance or per-session scroll acknowledgement.
    std::function<bool(std::uint32_t version)> settings_record_notice_scroll;
    std::function<bool(std::uint32_t version)> settings_record_notice;
    // Phase 10 production evidence. The capture provider gates the GPU
    // readback work; the remaining callbacks are cheap no-op observations
    // when the evidence session is idle.
    // Zero means idle; a new non-zero token identifies every capture window.
    std::function<std::uint64_t()> capture_generation;
    std::function<void(
        std::uint64_t capture_generation,
        std::uint32_t thread_id)> render;
    std::function<void(
        std::uint64_t capture_generation,
        std::uint32_t thread_id,
        std::chrono::nanoseconds latency,
        bool success)> resize;
    std::function<void(
        std::uint64_t capture_generation,
        bool non_empty,
        bool success)> pixel_probe;
    // Called by the validated game tick anchor before plugin Update callbacks.
    // This binds and drains the RuntimeDispatchers Game domain on that thread.
    std::function<std::size_t()> game_pump;
    std::function<std::size_t()> render_pump;
    // Mutation work is routed to the lifecycle domain once the production
    // composition root publishes an invoker. Standalone fixtures may leave
    // this empty and use the local fallback executor.
    std::function<std::uint32_t(std::function<void()>)> lifecycle_invoke;
    // Render callbacks use a fire-and-drain submission path so they never
    // synchronously wait for plugin load/reload or lifecycle I/O.
    std::function<std::uint32_t(std::function<void()>)> lifecycle_post;
    // Called during UI teardown after new actions are gated. It waits for
    // lifecycle invocations that may have outlived their bounded caller.
    std::function<bool(std::chrono::milliseconds)> lifecycle_drain;
    std::function<void(
        PlatformUiPerformanceStage,
        std::chrono::steady_clock::duration)> performance_probe;
    std::function<bool()> performance_probe_enabled;
    std::shared_ptr<abc::StructuredLogger> logger;
};

class RuntimeSession;
void BindPlatformDispatchers(PlatformDiagnostics& diagnostics, std::weak_ptr<RuntimeSession> session);

struct PlatformWindowAppearance {
    // Standalone hosts stay transparent unless their caller supplies an opaque backdrop.
    std::array<float, 4> clear_color{};
    bool show_in_taskbar{};
    bool close_exits{};
    bool allow_standalone_transparency{true};
    bool minimize_on_menu_toggle{};
    bool keep_attached_window_visible{};
    bool close_collapses_attached_menu{};
    int initial_width{1480};
    int initial_height{940};
    // Native handles are HWND values. These hooks run on the window's UI thread.
    std::function<void(void*)> setup_window;
    std::function<void(void*, std::uint32_t)> menu_command;
    std::function<std::array<float, 4>()> background_color;
};

void RunPlatform(
    const std::filesystem::path& root,
    const PlatformHostConfig& config,
    std::stop_token stop_token = {},
    abc::CoreMemoryServices memory_services = {},
    PlatformDiagnostics diagnostics = {},
    std::shared_ptr<PluginManager> plugins = {},
    PlatformWindowAppearance appearance = {});
[[nodiscard]] bool InitializePlatformUi(
    PluginManager& plugins,
    PlatformDiagnostics diagnostics,
    std::shared_ptr<PluginManager> plugin_owner);
// Worker prepares disk-backed content and lifecycle owners before rendering starts.
[[nodiscard]] bool PreparePlatformUi(
    PluginManager& plugins,
    PlatformDiagnostics diagnostics,
    std::shared_ptr<PluginManager> plugin_owner);
// Render activates an already prepared owner without constructing or draining one.
[[nodiscard]] bool ActivatePreparedPlatformUi(PluginManager& plugins) noexcept;
// Returns true only when the host-owned management shell changed to open.
[[nodiscard]] bool RevealPlatformUi() noexcept;
// Consumes a game-thread request on the UI thread, restores a closed
// management shell, and expands it. Returns true when a request was consumed.
[[nodiscard]] bool ApplyHostUiManagementExpansionRequest() noexcept;
// Uploads management-shell resources after the plugin scopes are prepared and
// before ImGui begins the next frame.
void PreparePlatformUiResources() noexcept;
[[nodiscard]] std::optional<PlatformSettingsSnapshot> ReadPlatformSettings(
    const std::function<PlatformSettingsSnapshot()>& provider) noexcept;
// Hosts pass the publication already sampled for this frame's input. An empty
// publication means that the read failed and must not be retried in this frame.
void DrawPlatformUi(const std::optional<PlatformSettingsSnapshot>& settings);
void DrawPlatformUi();
// The renderer consumes the active menu key while this is true, but must not
// collapse the surface before the settings recorder accepts that key.
[[nodiscard]] bool PlatformUiCapturingHotkey() noexcept;
// Refreshes the shell's occlusion rectangles from the plugin windows drawn this
// frame. The embedded host calls it right after plugins.Draw(); passing false
// clears the list so a suppressed plugin draw cannot leave stale rectangles.
void SyncPlatformPluginWindowRects(bool plugins_drawn);
// Flushes intents and deferred memory work after the render lock is released.
void FlushPlatformUiActions();
// Returns true only when the active UI owner has drained all callbacks and
// its ImGui context can be destroyed by the caller. A quarantined owner (or a
// shutdown handoff still in progress) returns false; the caller must retain
// the host generation instead of tearing down the context.
[[nodiscard]] bool ShutdownPlatformUi();
// Closes and retires the active owner without waiting for callbacks. The
// owner remains reachable in quarantine while late callbacks release captures.
// A true result means the handoff to quarantine was recorded; it does not
// authorize destruction of the ImGui context or host generation.
[[nodiscard]] bool QuarantinePlatformUi(
    std::chrono::milliseconds wait_timeout = std::chrono::milliseconds(100)) noexcept;
[[nodiscard]] bool PlatformUiQuarantined(const PluginManager* owner = nullptr) noexcept;
[[nodiscard]] bool StandaloneHostQuarantined(const PluginManager* owner = nullptr) noexcept;

ABC_NAMESPACE_END
