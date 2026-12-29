#pragma once

#include "abc/structured_logger.hpp"
#include "abc/i18n.hpp"


#include <abc/brand_abi_aliases.hpp>
#include <abc/plugin_service_extension.hpp>
#include <abc/plugin_ui_contracts.hpp>
#include "abc/hook_manager.hpp"
#include "abc/plugin_file_watcher.hpp"
#include "abc/plugin_config_watcher.hpp"
#include "abc/plugin_enablement.hpp"
#include "abc/ipc_registry.hpp"
#if ABC_SDK_HAS_MCP && ABC_ENABLE_MCP
#include "abc/mcp_service.hpp"
#endif
#include "abc/plugin_scope.hpp"
#include "abc/plugin_shadow_store.hpp"
#include "abc/pattern_service.hpp"

#include <array>
#include <atomic>
#include <filesystem>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>


ABC_NAMESPACE_BEGIN

struct UiResourceWorkerGate;
struct PluginCacheOwnerLease;

struct PluginUsageObservation {
    std::string id;
    std::chrono::system_clock::time_point observed_at;
};

struct CallbackMetricsView {
    std::uint64_t calls{};
    std::uint64_t faults{};
    std::uint64_t slow_calls{};
    double p50_milliseconds{};
    double p95_milliseconds{};
    double p99_milliseconds{};
    double mean_milliseconds{};
    double peak_milliseconds{};
    std::uint64_t calls_last_second{};
    std::array<float, 60> milliseconds_per_second{};
};

struct PluginServiceVersionView {
    std::string id;
    std::uint32_t version{};
};

struct PluginResourceCountsView {
    std::size_t ledger_resources{};
    std::size_t configs{};
    std::size_t self_tests{};
    std::size_t tasks{};
    std::size_t ipc_resources{};
    std::size_t commands{};
    std::size_t notifications{};
    std::size_t hooks{};
    std::size_t patches{};
    std::size_t windows{};
    std::size_t fonts{};
    std::size_t textures{};
    std::size_t hotkeys{};
#ifdef ABC_MENU_COUNT_FIELD
    std::size_t ABC_MENU_COUNT_FIELD{};
#endif
    std::size_t extension_resources{};
    std::vector<std::pair<std::string, std::size_t>> extension_counts;
};

struct PluginScopedCallbackMetricsView {
    std::uint64_t calls{};
    std::uint64_t faults{};
    std::uint64_t slow_calls{};
};

struct PluginPlatformDiagnosticsView {
    std::uint64_t logs_last_minute{};
    bool capability_enforced{};
    std::vector<std::string> capabilities;
    std::vector<PluginServiceVersionView> services;
    PluginResourceCountsView resources;
    std::size_t queued_tasks{};
    PluginScopedCallbackMetricsView scoped_callbacks;
    std::vector<abc::IpcEndpointDiagnostics> ipc_endpoints;
    std::vector<std::string> deny_reasons;
};

struct PluginView {
    std::string id;
    std::string name;
    std::string author;
    std::string version;
    std::filesystem::path source;
    std::filesystem::path package_directory;
    bool visible{true};
    bool visibility_control{};
    bool enabled{true};
    std::uint64_t generation{};
    std::string state{"active"};
    std::string status_reason;
    CallbackMetricsView update_metrics;
    CallbackMetricsView draw_metrics;
    CallbackMetricsView overlay_metrics;
    PluginPlatformDiagnosticsView platform_diagnostics;
    // A previous package may have been reactivated under a fresh callback generation.
    bool restored_after_failed_reload{};
};

enum class PluginSummaryChange { None, Visibility, Rows };

struct PluginRuntimeDiagnosticsSnapshot {
    std::uint32_t schema_version{1};
    std::vector<PluginView> plugins;
    std::vector<PluginExtensionServiceView> extension_services;
    bool extension_services_complete{true};
};

struct PluginCallbackBudgets {
    double update_slow_milliseconds{2.0};
    double draw_slow_milliseconds{4.0};
};

struct PluginMaintenanceTiming {
    std::chrono::steady_clock::duration retry_waiting_for_services{};
    std::chrono::steady_clock::duration poll_for_changes{};
};

enum class PluginCallbackEvidenceKind : std::uint8_t {
    Update,
    Draw,
    Overlay,
};

struct PluginCallbackEvidence {
    PluginCallbackEvidenceKind kind{PluginCallbackEvidenceKind::Update};
    std::string_view plugin_id;
    std::uint64_t generation{};
    std::uint32_t thread_id{};
    double duration_micros{};
    bool fault{};
};

struct PluginStopDiagnostic {
    std::string id;
    std::uint64_t generation{};
    bool drained{};
    bool timed_out{};
    std::size_t in_flight_callbacks{};
    std::size_t resources{};
    std::string reason;
};

// Returns true only after the Worker domain has accepted ownership of the
// callback. A rejected post leaves the resource request failed rather than
// indefinitely queued.
using UiResourceWorkerDispatcher = std::function<bool(
    std::string owner, std::uint64_t generation, std::function<void()> callback)>;
class PluginManager {
public:
    PluginManager(
        std::filesystem::path root,
        std::filesystem::path plugin_directory,
        abc::CoreMemoryServices memory_services = {},
        PluginCallbackBudgets callback_budgets = {},
        std::shared_ptr<abc::StructuredLogger> logger = {},
        abc::HotkeyDispatcher input_dispatcher = {},
        UiResourceWorkerDispatcher ui_resource_worker_dispatcher = {},
        abc::IpcPost ipc_post = {},
        std::unique_ptr<abc::HookBackend> hook_backend = {},
        std::shared_ptr<abc::HookManager> hooks = {},
        PluginHostOptions options = {},
        PluginUiServicesFactory ui_services_factory = {});
    virtual ~PluginManager();

    PluginManager(const PluginManager&) = delete;
    PluginManager& operator=(const PluginManager&) = delete;

    // Serializes lifecycle mutation while allowing unpublished plugin load
    // steps to yield the host execution gate.
    void RunLifecycleOperation(
        std::mutex& execution_mutex, std::function<void()> operation);
    [[nodiscard]] bool PluginLoadStepInProgress() const noexcept;
    void LoadAll();
    void ReloadAll();
    bool Reload(std::string_view plugin_id);
    bool SetEnabled(std::string_view plugin_id, bool enabled);
    void UnloadAll();
    // Stops and unloads every active generation using the supplied host deadline.
    // A false result means at least one generation was quarantined and its module
    // mapping was intentionally retained.
    bool StopForRuntime(std::chrono::milliseconds timeout = std::chrono::milliseconds(1000));
    void SetQueuedCallbackCanceller(
        std::function<void(std::string_view, std::uint64_t)> canceller);
    // Invokes a bounded host-owned restoration callback on the validated Game
    // dispatcher. A timeout may leave it running; quarantine retains its owner.
    void SetGameStopInvoker(
        std::function<std::uint32_t(std::function<void()>, std::chrono::milliseconds)> invoker);
    void SetGenerationInitializer(std::function<bool(std::string_view, std::uint64_t)> initializer);
    void SetProfileVariant(std::string variant);
    void SetCallbackEvidenceObserver(
        std::function<void(const PluginCallbackEvidence&)> observer);
    // Set before LoadAll. Coalesces successful starts and active plugins (including
    // those without frame callbacks), at most once a minute. Must only enqueue.
    void SetUsageObserver(std::function<void(std::vector<PluginUsageObservation>)> observer);
    [[nodiscard]] abc::PluginScope::CallbackLease AcquireCallback(
        std::string_view plugin_id, std::uint64_t generation) noexcept;
    [[nodiscard]] std::vector<PluginStopDiagnostic> StopDiagnostics() const;
    // Combined worker/lifecycle maintenance for plugin generations and
    // persisted UI window state.
    void Maintenance();
    void SetPerformanceDiagnosticsEnabled(bool enabled) noexcept;
    [[nodiscard]] bool PerformanceDiagnosticsEnabled() const noexcept;
    // Worker/lifecycle maintenance that can mutate plugin generations. The
    // host must serialize this with GameUpdate and Draw.
    [[nodiscard]] bool HasPendingMaintenance() const noexcept;
    PluginMaintenanceTiming MaintenancePluginState();
    // Worker-only window-state persistence. This uses the registry's own
    // synchronization, but callers must not hold a renderer/plugin gate: it
    // can perform filesystem I/O.
    void PersistUiWindowState();
    // Favorites are a shell preference that travels with the persisted UI
    // state. They never influence catalog validity, enablement, or loading.
    void SetPluginFavorite(std::string_view plugin_id, bool favorite) noexcept;
    [[nodiscard]] std::unordered_set<std::string> FavoritePlugins() const;
    // Must be called only from the validated game-thread anchor.
    void GameUpdate(double delta_seconds);
    void Draw(void* imgui_context, bool persistent_overlays_only = false);
    [[nodiscard]] bool HasHiddenRenderWork() const noexcept;
    void SetImGuiContext(void* imgui_context) noexcept;
    // Render and native window owners publish the table without running plugin code.
    enum class UiActivation { Immediate, OnMaintenance };
    void SetUiService(const abi::UiServiceV1* service, UiActivation activation = UiActivation::Immediate);
    // Must be set before LoadAll; locale and plugin catalogs are frozen per generation.
    void SetTranslator(std::shared_ptr<const abc::Translator> translator) noexcept;
    // Render ingress publishes host-normalized state. Persistent input state is
    // deliberately independent from the frame-local UI capture arbitration.
    void PublishInputFrame(
        const abc::InputFrameState& frame, abc::InputUiCaptureState capture = {});
    void PublishUiCapture(abc::InputUiCaptureState capture);
    [[nodiscard]] bool ConsumesGameKey(abc::InputKey key,abc::InputModifierMask modifiers,abc::InputUiCaptureState capture) const noexcept;
    void ResetInput(abc::InputResetReason reason) noexcept;
    void OnUiDeviceLost() noexcept;
    [[nodiscard]] bool OnUiDeviceRebuilt() noexcept;
    // Render infrastructure installs this bridge after an ImGui/D3D generation
    // is ready. The PluginManager never includes backend implementation headers.
    void SetUiResourceRenderBackend(
        std::shared_ptr<abc::UiResourceRenderBackend> backend) noexcept;
    void PrepareUiResources() noexcept;
    [[nodiscard]] bool ReadUiTexture(
        const std::shared_ptr<abc::PluginScope>& scope,
        abc::UiResourceHandle handle, std::span<std::uint8_t> destination) noexcept;
    // Prepares a host-owned texture whose scope is not part of a loaded
    // plugin generation.
    void PrepareUiTexture(
        const std::shared_ptr<abc::PluginScope>& scope,
        abc::UiResourceHandle handle) noexcept;
    [[nodiscard]] bool PushUiFont(
        const std::shared_ptr<abc::PluginScope>& scope,
        abc::UiResourceHandle handle) noexcept;
    [[nodiscard]] bool PopUiFont() noexcept;
    [[nodiscard]] bool DrawUiTexture(
        const std::shared_ptr<abc::PluginScope>& scope,
        abc::UiResourceHandle handle, float width, float height,
        std::uint32_t tint_rgba) noexcept;
    [[nodiscard]] bool DrawUiTextureEx(
        const std::shared_ptr<abc::PluginScope>& scope,
        abc::UiResourceHandle handle,
        const abc::UiTextureDrawRequest& request) noexcept;
    [[nodiscard]] bool QueueUiFontLoad(
        const std::shared_ptr<abc::PluginScope>& scope,
        abc::UiResourceHandle handle) noexcept;
    [[nodiscard]] bool QueueUiTextureLoad(
        const std::shared_ptr<abc::PluginScope>& scope,
        abc::UiResourceHandle handle) noexcept;

    [[nodiscard]] const void* RawProvider(std::string_view id, std::uint32_t version) const noexcept;
    [[nodiscard]] std::uint64_t ExtensionsRevision() const noexcept;
    [[nodiscard]] std::vector<PluginExtensionServiceView> ExtensionServices(bool* complete = nullptr) const;
    [[nodiscard]] std::vector<PluginView> Plugins() const;
    // Lightweight plugin list omitting per-plugin diagnostics/service/ledger
    // enumeration and callback percentile computation (for non-diagnostic UI).
    [[nodiscard]] std::vector<PluginView> PluginsSummary() const;
    // Pass the last summary from this manager. Visibility-only changes
    // preserve its row storage and do not affect sorting or filtering.
    [[nodiscard]] PluginSummaryChange RefreshPluginsSummary(std::vector<PluginView>& previous) const;
    [[nodiscard]] std::uint64_t PluginsGeneration() const noexcept {
        return plugins_generation_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t WindowVisibilityGeneration() const noexcept {
        // Registered windows and plugins using begin_window directly have independent
        // monotonic counters. A change to either invalidates the management view.
        return ui_resources_->WindowVisibilityGeneration() +
            plugin_window_visibility_epoch_.load(std::memory_order_acquire);
    }
    [[nodiscard]] PluginRuntimeDiagnosticsSnapshot DiagnosticsSnapshot() const;
    [[nodiscard]] std::string DiagnosticsJson() const;
    [[nodiscard]] std::vector<std::string> Events() const;
    [[nodiscard]] std::uint64_t EventsRevision() const noexcept {
        return events_revision_.load(std::memory_order_acquire);
    }
    [[nodiscard]] const std::filesystem::path& Directory() const noexcept { return plugin_directory_; }
    [[nodiscard]] const PluginLoadPolicy& LoadPolicy() const noexcept { return host_options_.load_policy; }
    [[nodiscard]] const abc::CoreMemoryServices& MemoryServices() const noexcept {
        return memory_services_;
    }
    [[nodiscard]] const abi::UiServiceV1* UiService() const noexcept { return ui_service_; }
    [[nodiscard]] abc::IPluginUiResourceRegistry& UiResources() noexcept { return *ui_resources_; }
    [[nodiscard]] const abc::IPluginUiResourceRegistry& UiResources() const noexcept {
        return *ui_resources_;
    }
    [[nodiscard]] abc::IPluginInputService& Input() noexcept { return *input_service_; }
    [[nodiscard]] const abc::IPluginInputService& Input() const noexcept { return *input_service_; }
    [[nodiscard]] const PluginCallbackBudgets& CallbackBudgets() const noexcept {
        return callback_budgets_;
    }
    [[nodiscard]] std::filesystem::path PackageDirectory(std::string_view plugin_id) const;
    bool SetVisible(std::string_view plugin_id, bool visible);
    void Log(abi::CoreLogLevelV1 level, std::string message);
    void LogPlugin(
        abi::CoreLogLevelV1 level,
        std::string message,
        std::string_view plugin_id,
        std::uint64_t generation);

private:
    struct LoadedPlugin;
    bool RevokeExtensions(LoadedPlugin&, std::chrono::steady_clock::time_point, PluginExtensionRevokePhase) noexcept;
    struct ActivationFailure {
        std::string message;
        bool dependency_blocked{};
    };
    void RefreshCatalog(bool reload);
    bool LoadInitialCatalog(const abc::PluginCatalogSnapshot& catalog);
    bool LoadCandidates(const std::vector<const abc::PluginCatalogEntry*>& candidates,
        const std::unordered_map<std::string, std::filesystem::path>& restored_sources = {});
    bool LoadCatalogEntry(const abc::PluginCatalogEntry& entry, ActivationFailure* failure = nullptr);
    bool LoadStagedCatalogEntry(
        const abc::PluginCatalogEntry& entry, abc::PluginShadowResult staged,
        ActivationFailure* failure = nullptr);
    void LogImpl(
        abi::CoreLogLevelV1 level,
        std::string message,
        std::string plugin_id,
        std::uint64_t generation);
    abi::StatusV1 RunGameStopCleanups(LoadedPlugin& plugin, std::chrono::steady_clock::time_point deadline);
    bool LoadBinary(
        const std::filesystem::path& source,
        const std::filesystem::path& binary,
        const std::filesystem::path& package_directory,
        abc::PluginShadowGeneration shadow_generation, ActivationFailure* failure = nullptr);
    void RunPluginLoadStep(std::function<void()> operation);
    bool CheckProviders(const abc::PluginManifest& manifest, std::string& reason) const;
    bool Activate(LoadedPlugin& plugin);
    bool RollbackActivation(LoadedPlugin& plugin);
    void QuarantineActivation(std::unique_ptr<LoadedPlugin> plugin, std::string reason);
    bool BindUiService(const abi::UiServiceV1* service) noexcept;
    void RetryWaitingForAdapterServices(std::uint64_t first_new_generation);
    void RetryWaitingPlugins(std::uint64_t first_new_generation);
    void PublishInactive(const abc::PluginCatalogEntry& entry, std::string state, std::string reason);
    std::optional<abc::PluginCatalogSnapshot> RunningCatalog(
        const abc::PluginCatalogSnapshot& catalog,
        const std::unordered_set<std::string>* changed_packages = nullptr) const;
    std::optional<abc::PluginEnablementStore> ReadEnablementChange();
    bool ReconcileEnablement(const abc::PluginCatalogSnapshot& catalog, std::string_view requested = {});
    void ReconcileWindowVisibility(LoadedPlugin& plugin) noexcept;
    void SetPersistentPluginWindowVisibility(
        std::string_view plugin_id, bool visible) noexcept;
    void UnloadIndices(
        const std::vector<std::size_t>& indices, bool retire_shadow_generations = true);
    bool UnloadIndicesWithDeadline(
        const std::vector<std::size_t>& indices,
        bool retire_shadow_generations,
        std::chrono::milliseconds timeout);
    [[nodiscard]] bool ReloadPackages(const std::vector<std::string>& package_names);
    bool ApplyPackageChanges(const abc::PluginCatalogSnapshot& catalog,
        const std::vector<std::string>& package_names, bool apply_enablement = false);
    void PollForChanges();
    void QueueEnablementReload() noexcept;
    void ApplyQueuedEnablementReload();
    void LoadPersistentUiWindowState();
    void SavePersistentUiWindowState(bool force = false) noexcept;

    PluginHostOptions host_options_;
    std::shared_ptr<const PluginCapabilityPolicy> capability_policy_;
    std::filesystem::path root_;
    std::filesystem::path plugin_directory_;
    std::unique_ptr<PluginCacheOwnerLease> cache_owner_;
    abc::CoreMemoryServices memory_services_;
    PluginCallbackBudgets callback_budgets_;
    std::shared_ptr<abc::StructuredLogger> logger_;
    std::shared_ptr<const abc::Translator> translator_;
    std::shared_ptr<abc::ResourceLedger> lifecycle_ledger_ =
        std::make_shared<abc::ResourceLedger>();
    std::unique_ptr<abc::ScopedPlatformServices> platform_services_;
#if ABC_SDK_HAS_MCP && ABC_ENABLE_MCP
    std::unique_ptr<abc::McpService> mcp_service_;
#endif
    std::unique_ptr<abc::IpcRegistry> ipc_registry_;
    std::vector<std::unique_ptr<LoadedPlugin>> plugins_;
    std::vector<std::unique_ptr<LoadedPlugin>> quarantined_plugins_;
    mutable std::mutex events_mutex_;
    std::vector<std::string> events_;
    std::atomic<std::uint64_t> events_revision_{1};
    std::atomic<std::uint64_t> plugins_generation_{1};
    std::atomic<std::uint64_t> plugin_window_visibility_epoch_{1};
    std::uint64_t last_prepared_ui_generation_{};
    std::uint64_t last_prepared_plugins_generation_{};
    const abc::UiResourceRenderBackend* last_prepared_ui_backend_{};
    std::unordered_map<std::string, PluginView> disabled_plugins_;
    void* imgui_context_{};
    const abi::UiServiceV1* ui_service_{};
    std::atomic<const abi::UiServiceV1*> pending_ui_service_{};
    std::uint64_t first_generation_with_ui_{};
    std::atomic<std::uint64_t> observed_adapter_service_revision_{};
    // Services can publish late without changing the adapter revision again (a Profile that
    // becomes ready, or a game tick hook that only starts on a later frame). Waiting plugins
    // therefore also retry on a slow timer instead of only on a revision change.
    std::chrono::steady_clock::time_point last_waiting_service_retry_{};
    std::optional<abc::PluginShadowStore> shadow_store_;
    // Rollback can reuse a staged package, but never its old callback identity.
    std::uint64_t next_plugin_generation_{1};
    abc::PluginFileWatcher file_watcher_;
    abc::PluginConfigFileWatcher enablement_file_watcher_;
    std::atomic_bool pending_enablement_reload_{};
    std::atomic<std::uint64_t> next_periodic_maintenance_ms_{};
    std::atomic_bool performance_diagnostics_enabled_{};
    std::atomic_bool plugin_load_step_in_progress_{};
    std::vector<std::string> deferred_package_changes_;
    abc::PluginCatalogReader catalog_reader_;
    abc::PluginEnablementStore enablement_store_;
    std::filesystem::path ui_window_state_file_;
    mutable std::mutex ui_window_state_mutex_;
    std::string ui_window_state_last_document_;
    std::chrono::steady_clock::time_point ui_window_state_last_save_{};
    mutable std::mutex plugin_window_visibility_mutex_;
    std::unordered_map<std::string, bool> plugin_window_visibility_;
    mutable std::mutex favorite_plugins_mutex_;
    std::unordered_set<std::string> favorite_plugins_;
    std::shared_ptr<abc::IPluginUiResourceRegistry> ui_resources_;
    PluginUiServices ui_services_;
    std::shared_ptr<abc::IPluginInputService> input_service_;
    UiResourceWorkerDispatcher ui_resource_worker_dispatcher_;
    std::shared_ptr<UiResourceWorkerGate> ui_resource_worker_gate_;
    mutable std::mutex ui_resource_backend_mutex_;
    std::shared_ptr<abc::UiResourceRenderBackend> ui_resource_render_backend_;
    std::function<void(std::string_view, std::uint64_t)> queued_callback_canceller_;
    std::function<bool(std::string_view, std::uint64_t)> generation_initializer_;
    std::string profile_variant_;
    std::function<std::uint32_t(std::function<void()>, std::chrono::milliseconds)> game_stop_invoker_;
    std::function<void(const PluginCallbackEvidence&)> callback_evidence_observer_;
    std::function<void(std::vector<PluginUsageObservation>)> usage_observer_;
    std::unordered_map<std::string, std::chrono::system_clock::time_point> pending_usage_;
    std::chrono::steady_clock::time_point last_usage_observation_{};
    mutable std::mutex stop_diagnostics_mutex_;
    std::vector<PluginStopDiagnostic> stop_diagnostics_;
};

class RuntimeSession;
// Install the runtime's matching activation and retirement callbacks before LoadAll.
void BindPluginDispatchers(PluginManager& plugins, std::weak_ptr<RuntimeSession> session);

ABC_NAMESPACE_END
