#pragma once
#include <abc/brand_config.hpp>

#include "abc/plugin_scope.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN

struct HookCallbackFrames;

struct HookBackendError final {
    enum class Code : std::uint32_t {
        None, InvalidArgument, NotExecutable, BadAllocation, DecodeFailed,
        RelocationFailed, ProtectFailed, NotEnoughSpace, OwnershipLost, AlreadyExists, DrainTimedOut, Unknown = 100
    };
    Code code{Code::None};
    std::uintptr_t ip{};
    std::string detail;
};

class HookBackend {
public:
    virtual ~HookBackend() = default;
    virtual bool Initialize() noexcept = 0;
    virtual void Uninitialize() noexcept = 0;
    virtual bool Create(void* target, void* detour, void** original, HookBackendError* error = nullptr) noexcept = 0;
    virtual bool Enable(void* target, HookBackendError* error = nullptr) noexcept = 0;
    virtual bool Disable(void* target, HookBackendError* error = nullptr) noexcept = 0;
    virtual bool Remove(void* target, HookBackendError* error = nullptr,
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5)) noexcept = 0;
    virtual bool QueueEnable(void* target) noexcept { return Enable(target); }
    virtual bool QueueDisable(void* target) noexcept { return Disable(target); }
    virtual bool ApplyQueued() noexcept { return true; }
};
using InlineHookBackend = HookBackend;
[[nodiscard]] std::unique_ptr<HookBackend> CreateMinHookBackend();

enum class HookTargetKind : std::uint8_t {
    CodeAddress = 1, PointerSlot = 2, ObjectVTableSlot = 3,
    Extension = 4, UnityMethodInfo = Extension
};
struct TargetKey final {
    HookTargetKind kind{HookTargetKind::CodeAddress};
    std::uintptr_t primary{};
    std::uint32_t secondary{};
    bool operator==(const TargetKey&) const = default;
};

// Host-owned strategies only. No method invokes plugin callbacks.
class Unhooker;
class PhysicalHookStrategy {
public:
    virtual ~PhysicalHookStrategy() = default;
    virtual const char* BackendName() const noexcept = 0;
    virtual bool Attach(void* entry_stub, std::atomic<void*>& entry_target,
                        std::uintptr_t* original, HookBackendError* error) noexcept = 0;
    virtual bool Detach(HookBackendError* error) noexcept = 0;
    // Detach restores ingress while preserving callable originals. Reclaim runs
    // outside manager locks after all host stubs have been redirected away.
    virtual bool Reclaim(std::chrono::steady_clock::time_point,HookBackendError*) noexcept { return true; }
    virtual bool Refresh(void*, HookBackendError*) noexcept { return true; }
    virtual const Unhooker* OriginalBytes() const noexcept { return nullptr; }
};

struct HookOptions final {
    std::int32_t priority{};
    bool follow_jmp{true};
    std::shared_ptr<PluginScope> scope;
};
struct HookCreateInfo final {
    std::uint64_t id{};
    std::uintptr_t original{};
    std::uintptr_t resolved_target{};
    std::uint32_t chain_index{};
};
struct HookAnchorInfo final {
    std::uintptr_t entry_stub{};
    std::uintptr_t raw_original{};
};
struct HookRecordView {
    std::string owner;
    std::uint64_t generation{};
    std::string label;
    void* target{};
    bool enabled{};
    HookTargetKind kind{HookTargetKind::CodeAddress};
    std::string backend_name;
    std::int32_t priority{};
    std::uint32_t chain_index{UINT32_MAX};
    std::uint32_t chain_length{};
    std::uint64_t in_flight{};
};
enum class HookRemoveResult { Removed, NotFound, TimedOut, ReentrantSelfRemove, BackendFailure };

class HookManager final {
public:
    using StrategyFactory = std::function<std::unique_ptr<PhysicalHookStrategy>()>;
    class CallbackLease final {
    public:
        CallbackLease() = default;
        ~CallbackLease();
        CallbackLease(CallbackLease&& other) noexcept;
        CallbackLease& operator=(CallbackLease&& other) noexcept;
        CallbackLease(const CallbackLease&) = delete;
        CallbackLease& operator=(const CallbackLease&) = delete;
        explicit operator bool() const noexcept { return frames_ || static_cast<bool>(scope_lease_); }
    private:
        friend class HookManager;
        CallbackLease(const HookManager* manager, std::uint64_t ticket,
                      std::shared_ptr<HookCallbackFrames> frames) noexcept;
        explicit CallbackLease(PluginScope::CallbackLease lease) noexcept;
        void Reset() noexcept;

        const HookManager* manager_{};
        std::uint64_t ticket_{};
        std::shared_ptr<HookCallbackFrames> frames_;
        PluginScope::CallbackLease scope_lease_;
    };

    HookManager(std::unique_ptr<HookBackend> backend,
                std::shared_ptr<ResourceLedger> ledger = std::make_shared<ResourceLedger>());
    ~HookManager();
    HookManager(const HookManager&) = delete;
    HookManager& operator=(const HookManager&) = delete;

    bool CreateHook(std::string owner, std::uint64_t generation, std::string label,
                    void* target, void* detour, HookCreateInfo* info,
                    HookOptions options = {}, HookBackendError* error = nullptr);
    bool CreateManagedHook(std::string owner, std::uint64_t generation, std::string label,
                    TargetKey key, void* detour, StrategyFactory factory, HookCreateInfo* info,
                    HookOptions options = {}, HookBackendError* error = nullptr);
    bool CreatePointerHook(std::string owner, std::uint64_t generation, std::string label,
                    TargetKey key, std::uint32_t method_count, void* detour, HookCreateInfo* info,
                    HookOptions options = {}, HookBackendError* error = nullptr);
    bool EnableHook(std::uint64_t id) noexcept;
    bool DisableHook(std::uint64_t id) noexcept;
    bool RefreshHook(std::uint64_t id) noexcept;
    HookRemoveResult RemoveHook(std::uint64_t id,
        std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) noexcept;
    bool EnableOwner(std::string_view owner, std::uint64_t generation) noexcept;
    bool DisableOwner(std::string_view owner, std::uint64_t generation) noexcept;
    bool RemoveOwner(std::string_view owner, std::uint64_t generation,
        std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) noexcept;

    // IDs address a grow-only table; stale handles cannot dereference freed nodes.
    bool TryEnterCallback(std::uint64_t id, const PluginScope* scope = nullptr,
                          std::uint64_t generation = 0, std::uint64_t* callback_lease = nullptr) noexcept;
    bool LeaveCallback(std::uint64_t id, const PluginScope* scope = nullptr) noexcept;
    bool LeaveCallbackLease(std::uint64_t callback_lease, const PluginScope* scope) noexcept;
    bool IsCurrentThreadInCallbackLease(std::uint64_t callback_lease, const PluginScope* scope) const noexcept;
    bool OwnsHook(std::uint64_t id, const PluginScope* scope, std::uint64_t generation) const noexcept;
    bool IsCurrentThreadInHook(std::uint64_t id, const PluginScope* scope = nullptr) const noexcept;
    CallbackLease AcquireCallback(std::uint64_t id) noexcept;
    std::optional<HookRecordView> State(std::uint64_t id) const;
    std::optional<HookAnchorInfo> FindAnchorInfo(TargetKey key) const noexcept;
    bool HasCodeAnchor(std::uintptr_t address) const noexcept;
    bool OwnsStubAddress(std::uintptr_t address) const noexcept;
    bool ReadOriginalBytes(std::uintptr_t address, void* out, std::size_t size) const noexcept;
    // Supplements a live-memory scan with pristine matches intersecting our
    // patched bytes. The caller merges these addresses with its normal results.
    std::vector<std::uintptr_t> FindMatchingHookedAnchors(
        std::uintptr_t section_begin, std::size_t section_size,
        std::span<const std::uint8_t> bytes, std::span<const std::uint8_t> mask) const;
    std::vector<std::uintptr_t> FindMatchingHookedAnchors(
        std::uintptr_t section_begin, std::size_t section_size,
        std::string_view ida_pattern) const;
    std::vector<HookRecordView> Snapshot() const;
    void SetErrorReporter(std::function<void(const HookBackendError&)> reporter);

    // Compatibility entry points preserve the requested physical target by default.
    bool Create(std::string owner, std::uint64_t generation, std::string label,
                void* target, void* detour, void** original,
                std::int32_t priority = 0, bool follow_jmp = false,
                std::uint64_t* id = nullptr);
    bool Enable(std::string_view owner, std::uint64_t generation, void* target) noexcept;
    bool Refresh(std::string_view owner, std::uint64_t generation, void* target) noexcept;
    bool Remove(std::string_view owner, std::uint64_t generation, void* target,
                std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) noexcept;
    CallbackLease AcquireCallback(std::string_view owner, std::uint64_t generation) noexcept;
    CallbackLease AcquireCallback(std::string_view owner, std::uint64_t generation, void* target) noexcept;
    std::shared_ptr<PluginScope> FindOwnerScope(std::string_view owner, std::uint64_t generation) const noexcept;
private:
    static bool LeaveCallbackLease(HookCallbackFrames& frames, const HookManager* manager,
                                   std::uint64_t ticket, const PluginScope* scope) noexcept;
    class Impl;
    std::unique_ptr<Impl> impl_;
};
ABC_NAMESPACE_END
