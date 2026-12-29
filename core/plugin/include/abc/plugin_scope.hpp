#pragma once

#include <abc/brand_config.hpp>
#if __has_include(<abc/product_names.hpp>)
#include <abc/product_names.hpp>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

ABC_NAMESPACE_BEGIN

enum class PluginResourceKind : std::uint8_t {
    Config,
    Subscription,
    Task,
    Ui,
    Hook,
    Patch,
    Texture,
    Ipc,
    Command,
    Window,
    Font,
    Input,
    Notification,
    Diagnostics,
    // Preserve the resource IDs published by each host before extraction.
    // Kinds introduced by the other host follow the original sequence.
#ifdef ABC_MENU_ITEM_ALIAS
    MenuItem,
    ABC_MENU_ITEM_ALIAS = MenuItem,
    Json,
    Web,
    GameStopCleanup,
    CameraControl,
    Scene,
    RuntimeSubscription,
    MotionControl,
#else
    Json,
    Scene,
    RuntimeSubscription,
    Web,
    GameStopCleanup,
    MotionControl,
    MenuItem,
    CameraControl,
#endif
#ifdef ABC_SCENE_ALIAS
    ABC_SCENE_ALIAS = Scene,
    ABC_SUBSCRIPTION_ALIAS = RuntimeSubscription,
    ABC_MOTION_ALIAS = MotionControl,
#endif
};

const char* PluginResourceKindName(PluginResourceKind kind) noexcept;

struct PluginResourceRecord {
    std::uint64_t token{};
    std::string owner;
    std::uint64_t generation{};
    PluginResourceKind kind{PluginResourceKind::Task};
    std::string label;
};

struct PluginScopeSnapshot {
    std::string owner;
    std::uint64_t generation{};
    bool accepting_callbacks{};
    bool lifecycle_allowed{};
    std::size_t in_flight_callbacks{};
    std::size_t resources{};
};

/* Owns the tokens for every resource the host holds on a plugin's behalf.
 *
 * Deliberately separate from PluginScope: the ledger is process-wide and keyed by
 * token, so it can answer "what is still registered?" even for a plugin whose scope
 * object is gone -- which is exactly the state after a failed unload. */
class ResourceLedger final {
public:
    using Revoker = std::function<void()>;

    [[nodiscard]] std::uint64_t Register(
        std::string owner, std::uint64_t generation,
        PluginResourceKind kind, std::string label, Revoker revoker = {});
    bool Release(std::uint64_t token) noexcept;
    bool ReleaseOwned(
        std::string_view owner, std::uint64_t generation, std::uint64_t token) noexcept;
#ifndef ABC_LEDGER_SINGLE_RELEASE
    bool Release(std::string_view owner, std::uint64_t generation, std::uint64_t token) noexcept {
        return ReleaseOwned(owner, generation, token);
    }
#endif
    /* Revoke everything owned by (owner, generation).  Returns how many were revoked. */
    std::size_t Revoke(std::string_view owner, std::uint64_t generation) noexcept;
    /* Staged shutdown: revoke everything except one category, so a resource can
     * survive across on_stop and be torn down afterwards. */
    std::size_t RevokeExcept(
        std::string_view owner, std::uint64_t generation,
        PluginResourceKind preserved_kind) noexcept;
    [[nodiscard]] std::vector<PluginResourceRecord> Snapshot(
        std::optional<std::string_view> owner = std::nullopt) const;

private:
    struct Entry {
        PluginResourceRecord record;
        Revoker revoker;
    };
    bool ReleaseMatching(
        std::uint64_t token, std::optional<std::string_view> owner,
        std::uint64_t generation) noexcept;
    std::size_t RevokeMatching(
        std::string_view owner, std::uint64_t generation,
        std::optional<PluginResourceKind> preserved_kind) noexcept;
    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, Entry> entries_;
    std::uint64_t next_token_{1};
};

class PluginScope final : public std::enable_shared_from_this<PluginScope> {
private:
    struct BarrierState;

public:
    /* RAII token representing "this plugin is executing right now".  While any lease
     * is alive on a generation, BeginStop cannot report the scope drained.  Move-only
     * so the count cannot be silently duplicated. */
    class CallbackLease final {
    public:
        CallbackLease() = default;
        ~CallbackLease();
        CallbackLease(CallbackLease&& other) noexcept;
        CallbackLease& operator=(CallbackLease&& other) noexcept;
        CallbackLease(const CallbackLease&) = delete;
        CallbackLease& operator=(const CallbackLease&) = delete;
        [[nodiscard]] explicit operator bool() const noexcept { return state_ != nullptr; }

    private:
        friend class PluginScope;
        explicit CallbackLease(std::shared_ptr<BarrierState> state) : state_(std::move(state)) {}
        void Reset() noexcept;
        std::shared_ptr<BarrierState> state_;
    };

    PluginScope(
        std::shared_ptr<ResourceLedger> ledger,
        std::string owner,
        std::uint64_t generation);

    [[nodiscard]] const std::string& Owner() const noexcept { return owner_; }
    [[nodiscard]] std::uint64_t Generation() const noexcept { return generation_; }
    [[nodiscard]] std::uint64_t Register(
        PluginResourceKind kind, std::string label, ResourceLedger::Revoker revoker = {});
    bool Release(std::uint64_t token) noexcept;
    /* Returns a lease only if the generation matches and callbacks are still being
     * accepted.  A null lease means "do not call into this plugin now". */
    [[nodiscard]] CallbackLease AcquireCallback(std::uint64_t generation) noexcept;
    // Paired fast path for host hook gates, which already retain this scope.
    [[nodiscard]] bool TryEnterCallbackFast(std::uint64_t generation) noexcept;
    void LeaveCallbackFast() noexcept;
    /* Freezes ordinary callbacks and resource registration. A lifecycle lease is
     * granted only after BeginStop has successfully drained existing callbacks. */
    bool FreezeCallbackSources() noexcept;
    [[nodiscard]] CallbackLease AcquireLifecycleLease(std::uint64_t generation) noexcept;
    /* Drains in-flight callbacks, up to `timeout`.  Returns false on timeout -- which
     * must be treated as "unload anyway would be unsafe", not as a warning. */
    [[nodiscard]] bool BeginStop(std::chrono::milliseconds timeout) noexcept;
    /* Host staged shutdown can preserve one resource category through on_stop.
     * The caller must finish with RevokeAll before on_unload or DLL release. */
    std::size_t RevokeAllExcept(PluginResourceKind preserved_kind) noexcept;
    std::size_t RevokeAll() noexcept;
    [[nodiscard]] std::vector<PluginResourceRecord> Resources() const;
    [[nodiscard]] PluginScopeSnapshot Snapshot() const;
    [[nodiscard]] std::size_t InFlightCallbacks() const noexcept;
    [[nodiscard]] bool SourcesFrozen() const noexcept;

private:
    std::shared_ptr<ResourceLedger> ledger_;
    std::string owner_;
    std::uint64_t generation_{};
    std::shared_ptr<BarrierState> barrier_;
};

ABC_NAMESPACE_END
