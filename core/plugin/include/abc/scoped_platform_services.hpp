#pragma once

#include <abc/pattern_service.hpp>
#include <abc/plugin_scope.hpp>
#include <abc/hook_manager.hpp>
#include <abc/brand_abi_aliases.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN



struct ScopedPluginServiceOwner final {
    std::shared_ptr<PluginScope> scope;
    std::filesystem::path state_directory;
    std::filesystem::path configuration_directory;
};

struct ScopedPlatformResourceCounts final {
    std::size_t configs{};
    std::size_t self_tests{};
    std::size_t tasks{};
    std::size_t commands{};
    std::size_t notifications{};
    std::size_t hooks{};
    std::size_t patches{};
};

struct ScopedPlatformDiagnosticsView final {
    std::size_t ledger_resources{};
    ScopedPlatformResourceCounts resources;
    std::size_t queued_tasks{};
    std::uint64_t callback_calls{};
    std::uint64_t callback_faults{};
    std::uint64_t slow_callbacks{};
};

enum class ScopedPlatformRevokePhase : std::uint8_t {
    PreStop,
    Final,
};

struct ScopedGameStopCleanup final {
    std::shared_ptr<PluginScope> scope;
    abi::GameStopCleanupV1 callback{};
    void* callback_user{};
};

// Host-owned service implementation for one PluginManager.  The SDK tables are
// per-plugin views, but their records live here so a resource can be revoked by
// the PluginScope ledger before an old DLL generation is released.
class ScopedPlatformServices final {
public:
    class Impl;

    ScopedPlatformServices(
        CoreMemoryServices memory_services,
        std::shared_ptr<ResourceLedger> ledger);
    ScopedPlatformServices(
        CoreMemoryServices memory_services,
        std::shared_ptr<ResourceLedger> ledger,
        std::unique_ptr<HookBackend> hook_backend);
    ScopedPlatformServices(CoreMemoryServices memory_services, std::shared_ptr<ResourceLedger> ledger,
                           std::shared_ptr<HookManager> hooks);
    ~ScopedPlatformServices();

    ScopedPlatformServices(const ScopedPlatformServices&) = delete;
    ScopedPlatformServices& operator=(const ScopedPlatformServices&) = delete;

    [[nodiscard]] std::shared_ptr<HookManager> Hooks() const noexcept;

    [[nodiscard]] abi::StatusV1 RegisterConfigSchema(
        const ScopedPluginServiceOwner& owner,
        std::string_view schema_id,
        std::uint32_t schema_version,
        abi::ByteSpanV1 schema_json,
        abi::GenerationHandleV1* handle) noexcept;
    [[nodiscard]] abi::StatusV1 UnregisterConfigSchema(
        const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept;
    [[nodiscard]] abi::StatusV1 ReadConfig(
        const ScopedPluginServiceOwner& owner,
        std::string_view schema_id,
        std::uint32_t* schema_version,
        abi::MutableByteSpanV1 destination,
        std::size_t* inout_size) noexcept;
    [[nodiscard]] abi::StatusV1 WriteConfig(
        const ScopedPluginServiceOwner& owner,
        std::string_view schema_id,
        std::uint32_t schema_version,
        abi::ByteSpanV1 document) noexcept;
    [[nodiscard]] abi::StatusV1 MigrateConfig(
        const ScopedPluginServiceOwner& owner,
        std::string_view schema_id,
        abi::ConfigMigrationV1 migration,
        void* migration_user) noexcept;

    [[nodiscard]] abi::StatusV1 ReadStorage(
        const ScopedPluginServiceOwner& owner,
        std::string_view relative_path,
        abi::MutableByteSpanV1 destination,
        std::size_t* inout_size) noexcept;
    [[nodiscard]] abi::StatusV1 WriteStorage(
        const ScopedPluginServiceOwner& owner,
        std::string_view relative_path,
        abi::ByteSpanV1 source) noexcept;
    [[nodiscard]] abi::StatusV1 RemoveStorage(
        const ScopedPluginServiceOwner& owner, std::string_view relative_path) noexcept;

    [[nodiscard]] abi::StatusV1 RuntimeInfo(
        const ScopedPluginServiceOwner& owner, abi::RuntimeInfoV1* snapshot) noexcept;
    [[nodiscard]] abi::StatusV1 RuntimeVersion(
        char* destination, std::size_t* inout_size) noexcept;

    [[nodiscard]] abi::StatusV1 RegisterSelfTest(
        const ScopedPluginServiceOwner& owner,
        std::string_view id,
        abi::DiagnosticSelfTestV1 callback,
        void* callback_user,
        abi::GenerationHandleV1* handle) noexcept;
    [[nodiscard]] abi::StatusV1 UnregisterSelfTest(
        const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept;
    [[nodiscard]] abi::StatusV1 RunSelfTest(
        const ScopedPluginServiceOwner& owner,
        std::string_view id,
        abi::MutableByteSpanV1 destination,
        std::size_t* inout_size) noexcept;
    [[nodiscard]] abi::StatusV1 DiagnosticsSnapshot(
        const ScopedPluginServiceOwner& owner,
        abi::MutableByteSpanV1 destination,
        std::size_t* inout_size) noexcept;
    // Host-only typed view used by the manager, pipe, and UI. It never calls
    // plugin code and is safe to collect while worker callbacks are queued.
    [[nodiscard]] ScopedPlatformDiagnosticsView Snapshot(
        const ScopedPluginServiceOwner& owner) const noexcept;

    [[nodiscard]] abi::StatusV1 Schedule(
        const ScopedPluginServiceOwner& owner,
        std::uint32_t delay_milliseconds,
        abi::TaskCallbackV1 callback,
        void* callback_user,
        abi::GenerationHandleV1* handle) noexcept;
    // Host-only identity check for callbacks dispatched by the scheduler.
    [[nodiscard]] bool IsWorkerThread() const noexcept;
    [[nodiscard]] abi::StatusV1 CancelTask(
        const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept;

#if ABC_SDK_HAS_UE5
    [[nodiscard]] static bool IsCurrentGameCallback(const PluginScope& scope) noexcept;
    [[nodiscard]] abi::StatusV1 RequestCameraControl(PluginScope& scope, std::uint32_t priority);
#endif

    [[nodiscard]] abi::StatusV1 RegisterGameStopCleanup(
        const ScopedPluginServiceOwner& owner, abi::GameStopCleanupV1 callback,
        void* callback_user, abi::GenerationHandleV1* handle) noexcept;
    [[nodiscard]] abi::StatusV1 UnregisterGameStopCleanup(
        const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept;
    // Only after Freeze + BeginStop. Copied records keep the generation alive
    // independently of the manager while a timed-out Game invocation completes.
    [[nodiscard]] std::vector<ScopedGameStopCleanup> GameStopCleanups(
        const ScopedPluginServiceOwner& owner) const;

    [[nodiscard]] abi::StatusV1 RegisterCommand(
        const ScopedPluginServiceOwner& owner,
        std::string_view name,
        std::string_view description,
        abi::CommandCallbackV1 callback,
        void* callback_user,
        abi::GenerationHandleV1* handle) noexcept;
    [[nodiscard]] abi::StatusV1 UnregisterCommand(
        const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept;
    [[nodiscard]] abi::StatusV1 InvokeCommand(
        const ScopedPluginServiceOwner& owner,
        std::string_view name,
        std::string_view arguments,
        abi::MutableByteSpanV1 destination,
        std::size_t* inout_size) noexcept;

    [[nodiscard]] abi::StatusV1 PostNotification(
        const ScopedPluginServiceOwner& owner,
        abi::NotificationSeverityV1 severity,
        std::string_view title,
        std::string_view body,
        std::uint32_t timeout_milliseconds,
        abi::GenerationHandleV1* handle) noexcept;
    [[nodiscard]] abi::StatusV1 DismissNotification(
        const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept;

    [[nodiscard]] abi::StatusV1 ResolveSignature(
        const ScopedPluginServiceOwner& owner,
        std::string_view module_name,
        std::string_view section_name,
        std::string_view pattern,
        std::uintptr_t* address,
        bool allow_recovery_io = true) noexcept;
    [[nodiscard]] abi::StatusV1 ResolveSignatures(
        const ScopedPluginServiceOwner& owner,
        std::string_view module_name,
        std::string_view section_name,
        const abi::StringViewV1* patterns,
        std::uint32_t count,
        std::uint32_t* status_codes,
        std::uintptr_t* addresses,
        bool allow_recovery_io = true) noexcept;
    [[nodiscard]] abi::StatusV1 ResolveSignatureLayout(
        const ScopedPluginServiceOwner& owner,
        const abi::SignatureLayoutRequestV2* request,
        std::uintptr_t* addresses, std::uint32_t address_count,
        std::uint32_t* offsets, std::uint32_t offset_count,
        bool allow_recovery_io = true) noexcept;
    [[nodiscard]] abi::StatusV1 CreateHook(
        const ScopedPluginServiceOwner& owner,
        const abi::HookRequestV1* request,
        std::uintptr_t* original,
        abi::GenerationHandleV1* handle) noexcept;
    [[nodiscard]] abi::StatusV1 CreateHookV2(const ScopedPluginServiceOwner& owner,
        const abi::HookSpecV2* spec, abi::HookInfoV2* info) noexcept;
    // Engine extensions prepare their physical strategy without exposing engine types here.
    struct HookInstallation final {
        abi::StatusV1 status;
        // V1 adapters retain their original CONFLICT status for physical failure.
        bool backend_failed{};
    };
    [[nodiscard]] HookInstallation InstallStrategyHook(
        const ScopedPluginServiceOwner& owner, TargetKey target, void* detour, std::string label,
        HookOptions options, HookManager::StrategyFactory factory, HookCreateInfo& info) noexcept;
    [[nodiscard]] abi::StatusV1 RefreshHook(
        const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept;
    [[nodiscard]] abi::StatusV1 ReadOriginalBytes(
        const ScopedPluginServiceOwner& owner, std::uintptr_t address,
        abi::MutableByteSpanV1 destination) noexcept;
    [[nodiscard]] abi::StatusV1 EnableHook(const ScopedPluginServiceOwner& owner,
        abi::GenerationHandleV1 handle) noexcept;
    [[nodiscard]] abi::StatusV1 DisableHook(const ScopedPluginServiceOwner& owner,
        abi::GenerationHandleV1 handle) noexcept;
    [[nodiscard]] abi::StatusV1 HookState(const ScopedPluginServiceOwner& owner,
        abi::GenerationHandleV1 handle, abi::HookStateV2* state) noexcept;
    [[nodiscard]] abi::StatusV1 ReadOriginalBytes(std::uintptr_t address,
        abi::MutableByteSpanV1 destination) noexcept;
    [[nodiscard]] abi::StatusV1 BeginHookCallback(const PluginScope* owner,
        abi::GenerationHandleV1 hook, abi::GenerationHandleV1* lease) noexcept;
    [[nodiscard]] abi::StatusV1 EndHookCallback(const PluginScope* owner,
        abi::GenerationHandleV1 lease) noexcept;
    [[nodiscard]] abi::StatusV1 ReleaseHook(
        const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept;
    [[nodiscard]] abi::StatusV1 BeginHookCallback(
        const ScopedPluginServiceOwner& owner,
        abi::GenerationHandleV1 hook,
        abi::GenerationHandleV1* callback_lease) noexcept;
    [[nodiscard]] abi::StatusV1 EndHookCallback(
        const ScopedPluginServiceOwner& owner,
        abi::GenerationHandleV1 callback_lease) noexcept;
    [[nodiscard]] abi::StatusV1 ApplyPatch(
        const ScopedPluginServiceOwner& owner,
        std::uintptr_t address,
        abi::ByteSpanV1 replacement,
        std::string_view label,
        abi::GenerationHandleV1* handle) noexcept;
    [[nodiscard]] abi::StatusV1 ReleasePatch(
        const ScopedPluginServiceOwner& owner, abi::GenerationHandleV1 handle) noexcept;

    // PreStop disables hooks before on_stop, preserving their handles and the
    // configuration/game-stop records while revoking other platform records.
    // Final revokes every remaining scoped resource before on_unload. A failed
    // hook drain/removal leaves its record intact so the caller can quarantine
    // the generation instead of unmapping its DLL.
    [[nodiscard]] bool RevokeScope(
        const ScopedPluginServiceOwner& owner,
        std::chrono::steady_clock::time_point deadline,
        ScopedPlatformRevokePhase phase = ScopedPlatformRevokePhase::Final) noexcept;

private:
    std::unique_ptr<Impl> impl_;
};

ABC_NAMESPACE_END
