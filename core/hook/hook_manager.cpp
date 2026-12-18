#include "abc/hook_manager.hpp"
#include "abc/thread_local_value.hpp"
#include "abc/stub_pool.hpp"
#include "abc/unhooker.hpp"
#include "abc/target_resolver.hpp"
#include "abc/address_space_report.hpp"
#include "abc/pointer_slot_strategy.hpp"
#include "far_inline_hook.hpp"
#include <Windows.h>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <new>
#include <stdexcept>
#include <unordered_map>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace {
constexpr std::uint64_t kStopping = 1ull << 63;
constexpr std::uint64_t kEnabled = 1ull << 62;
constexpr std::uint64_t kCount = kEnabled - 1;

struct KeyHash {
    std::size_t operator()(const TargetKey& key) const noexcept {
        return std::hash<std::uintptr_t>{}(key.primary) ^
            (std::size_t{key.secondary} << 3) ^ static_cast<std::size_t>(key.kind);
    }
};
struct ActiveHook {
    const void* manager{};
    std::uint64_t id{};
    const PluginScope* scope{};
    void* node{};
    std::uint64_t callback_lease{};
};
}

struct HookCallbackFrames {
    SRWLOCK mutex = SRWLOCK_INIT;
    std::array<ActiveHook, 256> frames{};
    std::size_t depth{};
};

namespace {
class CallbackFramesLock final {
public:
    explicit CallbackFramesLock(HookCallbackFrames& frames) noexcept : mutex_(frames.mutex) {
        AcquireSRWLockExclusive(&mutex_);
    }
    ~CallbackFramesLock() { ReleaseSRWLockExclusive(&mutex_); }
private:
    SRWLOCK& mutex_;
};

// A transferable C++ lease keeps its origin's frames alive through thread exit.
ThreadLocalObject<std::shared_ptr<HookCallbackFrames>> g_active_hooks;

struct PreserveLastError final {
    DWORD value{GetLastError()};
    ~PreserveLastError() { SetLastError(value); }
};

class InlineCodeStrategy final : public PhysicalHookStrategy {
public:
    InlineCodeStrategy(HookBackend& backend, std::uintptr_t target)
        : backend_(backend), target_(reinterpret_cast<void*>(target)), unhooker_(target) {}
    const char* BackendName() const noexcept override { return far_ ? "InlineAbs14" : "MinHook"; }
    bool Attach(void* stub, std::atomic<void*>& entry, std::uintptr_t* original, HookBackendError* error) noexcept override {
        if (!unhooker_.Valid()) {
            if (error) {
                error->code=HookBackendError::Code::DecodeFailed;
                error->ip=reinterpret_cast<std::uintptr_t>(target_);
                try { error->detail="could not snapshot the executable entry before patching"; } catch (...) {}
            }
            return false;
        }
        void* raw{};
        HookBackendError create_error;
        if (!backend_.Create(target_, stub, &raw, &create_error)) {
            if (create_error.code != HookBackendError::Code::NotEnoughSpace) {
                if (error) *error = std::move(create_error);
                return false;
            }
            far_.reset(new (std::nothrow) detail::FarInlineHook);
            if (!far_) {
                if (error) error->code = HookBackendError::Code::BadAllocation;
                return false;
            }
            if (!far_->Attach(reinterpret_cast<std::uintptr_t>(target_), stub, original, entry, error))
                return false;
            unhooker_.TrimAfterHook();
            return true;
        }
        created_ = true;
        *original = reinterpret_cast<std::uintptr_t>(raw);
        entry.store(raw, std::memory_order_release);
        if (!backend_.Enable(target_, error)) return false;
        unhooker_.TrimAfterHook();
        return true;
    }
    bool Detach(HookBackendError* error) noexcept override {
        if (far_) return far_->Detach(error);
        if (!created_) return true;
        return backend_.Disable(target_,error);
    }
    bool Reclaim(std::chrono::steady_clock::time_point deadline,HookBackendError* error) noexcept override {
        if (far_) return far_->Reclaim(deadline, error);
        if (!created_) return true;
        if (!backend_.Remove(target_,error,deadline)) return false;
        created_ = false;
        return true;
    }
    const Unhooker* OriginalBytes() const noexcept override { return &unhooker_; }
private:
    HookBackend& backend_;
    void* target_{};
    Unhooker unhooker_;
    std::unique_ptr<detail::FarInlineHook> far_;
    bool created_{};
};
}

class HookManager::Impl final {
public:
    struct Anchor;
    struct alignas(64) Node final {
        std::atomic<std::uint64_t> gate{0};
        std::mutex drain_mutex;
        std::condition_variable drain_cv;
        std::uint64_t id{};
        std::uint64_t sequence{};
        std::int32_t priority{};
        std::string owner;
        std::uint64_t generation{};
        std::string label;
        std::uint64_t ledger_token{};
        std::shared_ptr<PluginScope> scope;
        const PluginScope* scope_identity{};
        void* detour{};
        void* requested_target{};
        StubSlot entry_gate;
        StubSlot next;
        std::shared_ptr<Anchor> anchor;
        bool removed{};
        bool managed_scope{};
    };
    struct Anchor final {
        enum class Retirement { Active, Stopping, Detached, Reclaiming };
        TargetKey key;
        std::uintptr_t raw{};
        StubSlot entry;
        std::unique_ptr<PhysicalHookStrategy> strategy;
        std::vector<Node*> nodes; // Includes tombstones so cached Original follows later edits.
        Retirement retirement{Retirement::Active};
    };
    // Each page is published once and never moved; readers need no mutex/refcount.
    static constexpr std::size_t kPageSize = 1024;
    static constexpr std::size_t kPageCount = 1024;
    struct NodePage { std::array<std::atomic<Node*>, kPageSize> slots{}; };
    std::array<std::atomic<NodePage*>, kPageCount> pages{};
    std::vector<std::unique_ptr<NodePage>> page_storage;
    std::vector<std::unique_ptr<Node>> storage;
    std::unordered_map<TargetKey, std::shared_ptr<Anchor>, KeyHash> anchors;
    std::unique_ptr<HookBackend> backend;
    std::shared_ptr<ResourceLedger> ledger;
    mutable std::mutex mutex;
    StubPool pool;
    ShadowVTableRegistry shadows;
    std::uint64_t next_id{};
    std::atomic<std::uint64_t> next_callback_lease{};
    std::atomic<std::uintptr_t> min_hooked_addr{UINTPTR_MAX};
    std::atomic<std::uintptr_t> max_hooked_addr{};
    bool initialized{};
    std::function<void(const HookBackendError&)> reporter;

    Impl(std::unique_ptr<HookBackend> backend, std::shared_ptr<ResourceLedger> ledger)
        : backend(std::move(backend)), ledger(std::move(ledger)) {}
    void Report(const HookBackendError& error) noexcept {
        try {
            std::function<void(const HookBackendError&)> callback;
            { std::scoped_lock lock(mutex); callback = reporter; }
            if (callback) callback(error);
        } catch (...) {}
    }
    Node* Find(std::uint64_t id) const noexcept {
        if (!id || id >= kPageSize * kPageCount) return nullptr;
        auto* page = pages[id / kPageSize].load(std::memory_order_acquire);
        return page ? page->slots[id % kPageSize].load(std::memory_order_acquire) : nullptr;
    }
    void PreparePage(std::uint64_t id) {
        if (id >= kPageSize * kPageCount) throw std::bad_alloc();
        if (pages[id / kPageSize].load(std::memory_order_relaxed)) return;
        auto page = std::make_unique<NodePage>();
        auto* address = page.get();
        page_storage.push_back(std::move(page));
        pages[id / kPageSize].store(address, std::memory_order_release);
    }
    void Publish(Node& node) noexcept {
        pages[node.id / kPageSize].load(std::memory_order_relaxed)->slots[node.id % kPageSize].store(
            &node, std::memory_order_release);
    }
    static bool Active(const Node& node) noexcept {
        return (node.gate.load(std::memory_order_relaxed) & (kEnabled | kStopping)) == kEnabled;
    }
    static void Rebuild(Anchor& anchor) noexcept {
        if (anchor.retirement == Anchor::Retirement::Detached ||
            anchor.retirement == Anchor::Retirement::Reclaiming) return;
        void* next = reinterpret_cast<void*>(anchor.raw);
        for (auto it = anchor.nodes.rbegin(); it != anchor.nodes.rend(); ++it) {
            auto& node = **it;
            node.next.target_slot->store(next, std::memory_order_release);
            node.entry_gate.target_slot->store(Active(node) ? node.detour : node.next.code_address,
                                              std::memory_order_release);
            if (Active(node)) next = node.entry_gate.code_address;
        }
        anchor.entry.target_slot->store(next, std::memory_order_release);
    }
    void RetireSources(Anchor& anchor) noexcept {
        void* fallback = reinterpret_cast<void*>(anchor.key.kind == HookTargetKind::CodeAddress
            ? anchor.key.primary : anchor.raw);
        pool.Retire(anchor.entry,fallback);
        for (auto* node : anchor.nodes) {
            pool.Retire(node->next,fallback);
            pool.Retire(node->entry_gate,node->next.code_address);
        }
    }
    static void LeaveNode(Node& node) noexcept {
        auto state = node.gate.load(std::memory_order_relaxed);
        for (;;) {
            if ((state & kStopping) && (state & kCount) == 1) {
                // Publish the last departure under the waiter's lock. Once
                // drained, the manager can destroy the node and its notifier.
                std::scoped_lock lock(node.drain_mutex);
                node.gate.fetch_sub(1, std::memory_order_release);
                node.drain_cv.notify_all();
                return;
            }
            if (node.gate.compare_exchange_weak(
                    state, state - 1, std::memory_order_release, std::memory_order_relaxed))
                return;
        }
    }
    HookRecordView View(const Node& node) const {
        HookRecordView view;
        view.owner = node.owner; view.generation = node.generation; view.label = node.label;
        view.priority = node.priority;
        const auto state = node.gate.load(std::memory_order_relaxed);
        view.enabled = (state & (kEnabled | kStopping)) == kEnabled;
        view.in_flight = state & kCount;
        if (node.anchor) {
            const auto& anchor = *node.anchor;
            view.target = reinterpret_cast<void*>(anchor.key.primary);
            view.kind = anchor.key.kind;
            view.backend_name = anchor.strategy->BackendName();
            std::uint32_t active_index{};
            for (const auto* candidate : anchor.nodes) {
                if (!candidate->removed) ++view.chain_length;
                if (candidate == &node && view.enabled) view.chain_index = active_index;
                if (Active(*candidate)) ++active_index;
            }
        }
        return view;
    }
    // Widen before patching. Keep the bounds conservative across detach and
    // reattach so a concurrent reader cannot miss a live patch.
    void IncludeHookAddress(std::uintptr_t entry) noexcept {
        const auto first = entry - (std::min)(entry, std::uintptr_t{Unhooker::kHotPatchPrefix});
        const auto last = entry + (std::min)(UINTPTR_MAX - entry,
                                            std::uintptr_t{Unhooker::kMaximumEntryBytes - 1});
        if (first < min_hooked_addr.load()) min_hooked_addr.store(first);
        if (last > max_hooked_addr.load()) max_hooked_addr.store(last);
    }

    bool MayOverlapHook(std::uintptr_t first, std::size_t size) const noexcept {
        const auto lowest = min_hooked_addr.load();
        const auto highest = max_hooked_addr.load();
        return size && lowest <= highest && first <= highest &&
            (first >= lowest || size > lowest - first);
    }

    std::uint64_t FindOwner(std::string_view owner, std::uint64_t generation, void* target = nullptr,
                            bool include_stopping = false) const noexcept {
        for (const auto& node : storage) {
            if (!node->removed && (include_stopping || !(node->gate.load(std::memory_order_acquire) & kStopping)) &&
                node->owner == owner && node->generation == generation &&
                (!target || node->requested_target == target ||
                    (node->anchor && node->anchor->key.primary == reinterpret_cast<std::uintptr_t>(target)))) return node->id;
        }
        return 0;
    }
    HookRemoveResult Remove(const std::vector<Node*>& nodes, std::chrono::milliseconds timeout,
                            HookManager& manager, bool stop_scopes = false, bool only_managed_scopes = false) {
        std::vector<HookBackendError> diagnostics;
        diagnostics.reserve(nodes.size()*2);
        std::vector<std::uint64_t> tokens;
        tokens.reserve(nodes.size());
        std::vector<std::shared_ptr<Anchor>> retiring;
        retiring.reserve(nodes.size());
        std::vector<std::shared_ptr<PluginScope>> scopes;
        if (stop_scopes) scopes.reserve(nodes.size());
        for (const auto* node : nodes)
            if (manager.IsCurrentThreadInHook(node->id)) return HookRemoveResult::ReentrantSelfRemove;
        {
            std::scoped_lock lock(mutex);
            for (auto* node : nodes) {
                if (stop_scopes && node->scope && (!only_managed_scopes || node->managed_scope) &&
                    std::find(scopes.begin(), scopes.end(), node->scope) == scopes.end())
                    scopes.push_back(node->scope);
                node->gate.fetch_or(kStopping, std::memory_order_acq_rel);
                node->gate.fetch_and(~kEnabled, std::memory_order_release);
            }
            for (auto* node : nodes) if (node->anchor) Rebuild(*node->anchor);
        }
        FlushProcessWriteBuffers();
        const auto deadline = timeout == std::chrono::milliseconds::max()
            ? std::chrono::steady_clock::time_point::max() : std::chrono::steady_clock::now() + timeout;
        for (auto* node : nodes) {
            std::unique_lock lock(node->drain_mutex);
            if (!node->drain_cv.wait_until(lock, deadline, [&] {
                    return !(node->gate.load(std::memory_order_acquire) & kCount);
                })) return HookRemoveResult::TimedOut;
        }
        for (const auto& scope : scopes) {
            const auto remaining = deadline == std::chrono::steady_clock::time_point::max()
                ? std::chrono::milliseconds::max()
                : (std::max)(std::chrono::milliseconds::zero(),
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()));
            if (!scope->BeginStop(remaining)) return HookRemoveResult::TimedOut;
        }
        bool detached = true;
        {
            std::scoped_lock lock(mutex);
            for (auto* node : nodes) {
                if (node->removed) continue;
                node->removed = true;
                tokens.push_back(std::exchange(node->ledger_token, 0));
                // The node's immutable identity remains available to stale handles.
                node->scope.reset();
            }
            for (auto* node : nodes) {
                auto anchor = node->anchor;
                if (!anchor) continue;
                if (std::any_of(anchor->nodes.begin(), anchor->nodes.end(),
                    [](const Node* candidate) { return !candidate->removed; })) continue;
                if (std::find(retiring.begin(),retiring.end(),anchor) != retiring.end()) continue;
                if (anchor->retirement == Anchor::Retirement::Reclaiming) { detached=false; continue; }
                HookBackendError error;
                if (anchor->retirement != Anchor::Retirement::Detached) {
                    anchor->retirement=Anchor::Retirement::Stopping;
                    if (!anchor->strategy->Detach(&error)) {
                        detached = false;
                        diagnostics.push_back(std::move(error));
                        continue;
                    }
                    // Restore the physical entry BEFORE redirecting stubs to it.
                    // Keep the trampoline alive until no CPU can still use it.
                    anchor->retirement=Anchor::Retirement::Detached;
                    RetireSources(*anchor);
                }
                if (error.code != HookBackendError::Code::None) diagnostics.push_back(std::move(error));
                anchor->retirement=Anchor::Retirement::Reclaiming;
                retiring.push_back(std::move(anchor));
            }
        }
        FlushProcessWriteBuffers();
        for (const auto& anchor : retiring) {
            HookBackendError error;
            const bool reclaimed=anchor->strategy->Reclaim(deadline,&error);
            {
                std::scoped_lock lock(mutex);
                if (reclaimed) {
                    for (auto* node : anchor->nodes) node->anchor.reset();
                    anchors.erase(anchor->key);
                } else {
                    anchor->retirement=Anchor::Retirement::Detached;
                    detached=false;
                }
            }
            if (error.code != HookBackendError::Code::None) diagnostics.push_back(std::move(error));
        }
        for (auto token : tokens) if (ledger && token) ledger->Release(token);
        for (const auto& error : diagnostics) Report(error);
        return detached ? HookRemoveResult::Removed : HookRemoveResult::BackendFailure;
    }
};

HookManager::HookManager(std::unique_ptr<HookBackend> backend, std::shared_ptr<ResourceLedger> ledger)
    : impl_(std::make_unique<Impl>(std::move(backend), std::move(ledger))) {}
HookManager::~HookManager() {
    std::vector<Impl::Node*> nodes;
    {
        std::scoped_lock lock(impl_->mutex);
        for (auto& node : impl_->storage) if (!node->removed || node->anchor) nodes.push_back(node.get());
    }
    // A timed-out generation must retain host gates/trampolines as well as its DLL.
    if (impl_->Remove(nodes, std::chrono::milliseconds(5000), *this, true, true) != HookRemoveResult::Removed) {
        static_cast<void>(impl_.release());
        return;
    }
    if (impl_->initialized) impl_->backend->Uninitialize();
}

bool HookManager::CreateHook(std::string owner, std::uint64_t generation, std::string label,
    void* target, void* detour, HookCreateInfo* info, HookOptions options, HookBackendError* error) {
    return CreateManagedHook(std::move(owner), generation, std::move(label),
        {HookTargetKind::CodeAddress, reinterpret_cast<std::uintptr_t>(target)}, detour, {},
        info, std::move(options), error);
}

bool HookManager::CreateManagedHook(std::string owner, std::uint64_t generation, std::string label,
    TargetKey key, void* detour, StrategyFactory factory, HookCreateInfo* info, HookOptions options, HookBackendError* error) {
    if (!info || owner.empty() || !key.primary || !detour) return false;
    HookBackendError local_error;
    if (!error) error = &local_error;
    if (!IsHookExecutable(reinterpret_cast<std::uintptr_t>(detour)) ||
        (options.scope && (options.scope->Owner()!=owner || options.scope->Generation()!=generation ||
                           options.scope->SourcesFrozen()))) {
        error->code=HookBackendError::Code::InvalidArgument;
        error->detail="hook detour or scope identity is invalid";
        return false;
    }
    *info = {};
    std::unique_lock lock(impl_->mutex);
    const auto requested_target = key.primary;
    std::shared_ptr<Impl::Anchor> anchor;
    Impl::Node* node{};
    bool fresh{};
    try {
        if (key.kind == HookTargetKind::CodeAddress) {
            key.primary = FollowJmp(key.primary, options.follow_jmp, [&](std::uintptr_t address) {
                return impl_->anchors.contains({HookTargetKind::CodeAddress, address}) ||
                    impl_->pool.OwnsCodeAddress(reinterpret_cast<void*>(address));
            });
            if (impl_->pool.OwnsCodeAddress(reinterpret_cast<void*>(key.primary))) {
                error->code=HookBackendError::Code::InvalidArgument;
                error->detail="immutable host dispatch stubs cannot be physical hook targets";
                return false;
            }
        }
        auto found = impl_->anchors.find(key);
        if (found != impl_->anchors.end()) {
            anchor = found->second;
            if (anchor->retirement != Impl::Anchor::Retirement::Active) {
                error->code=HookBackendError::Code::AlreadyExists;
                error->detail="target physical hook is still draining";
                return false;
            }
            if (key.kind == HookTargetKind::UnityMethodInfo &&
                !anchor->strategy->Refresh(anchor->entry.code_address,error)) {
                error->code=HookBackendError::Code::OwnershipLost;
                if (error->detail.empty()) error->detail="managed dispatch alias refresh lost ownership";
                throw std::runtime_error("managed hook refresh failed");
            }
        }
        else {
            anchor = std::make_shared<Impl::Anchor>();
            anchor->key = key;
            anchor->entry = impl_->pool.Acquire(reinterpret_cast<void*>(key.primary));
            if (factory) anchor->strategy = factory();
            else if (key.kind == HookTargetKind::CodeAddress) {
                if (!impl_->initialized) {
                    if (!impl_->backend || !impl_->backend->Initialize()) return false;
                    impl_->initialized = true;
                }
                anchor->strategy = std::make_unique<InlineCodeStrategy>(*impl_->backend, key.primary);
            }
            if (!anchor->strategy) {
                error->code=HookBackendError::Code::InvalidArgument;
                error->ip=key.primary;
                error->detail="hook target layout or physical source is invalid";
                return false;
            }
            impl_->anchors.emplace(key, anchor);
            fresh = true;
        }
        // All throwing bookkeeping happens before the physical hook can run.
        auto owned = std::make_unique<Impl::Node>();
        node = owned.get();
        node->id = ++impl_->next_id; node->sequence = node->id;
        node->owner = std::move(owner); node->generation = generation;
        node->label = std::move(label); node->priority = options.priority;
        node->scope = std::move(options.scope);
        if (!node->scope) {
            // Host compatibility callers share one barrier for their owner,
            // just as explicit plugin generations share their supplied scope.
            const auto* sibling = impl_->Find(impl_->FindOwner(node->owner, generation));
            node->managed_scope = !sibling || sibling->managed_scope;
            node->scope = sibling ? sibling->scope
                : std::make_shared<PluginScope>(impl_->ledger, node->owner, generation);
        }
        if (node->scope->SourcesFrozen()) {
            error->code = HookBackendError::Code::OwnershipLost;
            error->detail = "hook owner generation is stopping";
            throw std::runtime_error("hook scope stopped");
        }
        node->scope_identity = node->scope.get();
        node->detour = detour; node->requested_target = reinterpret_cast<void*>(requested_target);
        node->anchor = anchor;
        node->next = impl_->pool.Acquire(reinterpret_cast<void*>(anchor->raw ? anchor->raw : key.primary));
        node->entry_gate = impl_->pool.Acquire(node->next.code_address);
        impl_->PreparePage(node->id);
        anchor->nodes.reserve(anchor->nodes.size() + 1);
        impl_->storage.reserve(impl_->storage.size() + 1);
        node->ledger_token = impl_->ledger ? impl_->ledger->Register(node->owner, generation, PluginResourceKind::Hook, node->label) : 0;
        impl_->storage.push_back(std::move(owned));
        anchor->nodes.push_back(node);
        std::sort(anchor->nodes.begin(), anchor->nodes.end(), [](const auto* left, const auto* right) {
            return left->priority != right->priority ? left->priority > right->priority : left->sequence < right->sequence;
        });
        if (fresh && key.kind == HookTargetKind::CodeAddress) impl_->IncludeHookAddress(key.primary);
        if (fresh && !anchor->strategy->Attach(anchor->entry.code_address, *anchor->entry.target_slot, &anchor->raw, error)) {
            throw std::runtime_error("physical hook attach failed");
        }
        Impl::Rebuild(*anchor);
        // Creation leaves the hook disabled. Only enabled hooks have a chain index.
        *info = {node->id, reinterpret_cast<std::uintptr_t>(node->next.code_address), key.primary, UINT32_MAX};
        impl_->Publish(*node);
        return true;
    } catch (...) {
        if (error && error->code == HookBackendError::Code::None) error->code = HookBackendError::Code::BadAllocation;
        if (node) {
            // node may not yet have been transferred to storage if allocation failed.
            const auto stored = std::find_if(impl_->storage.begin(), impl_->storage.end(),
                [&](const auto& candidate) { return candidate.get() == node; });
            if (stored != impl_->storage.end()) {
                node->gate.store(kStopping, std::memory_order_release);
                node->removed = true;
                if (node->ledger_token && impl_->ledger) impl_->ledger->Release(std::exchange(node->ledger_token, 0));
                node->scope.reset();
            } else node = nullptr;
        }
        bool reclaim{};
        if (fresh && anchor) {
            anchor->retirement=Impl::Anchor::Retirement::Stopping;
            if (anchor->strategy->Detach(nullptr)) {
                impl_->RetireSources(*anchor);
                anchor->retirement=Impl::Anchor::Retirement::Reclaiming;
                reclaim=true;
            }
        }
        lock.unlock();
        if (reclaim) {
            FlushProcessWriteBuffers();
            const bool reclaimed=anchor->strategy->Reclaim(std::chrono::steady_clock::now()+std::chrono::seconds(5),nullptr);
            std::scoped_lock cleanup_lock(impl_->mutex);
            if (reclaimed) {
                for (auto* candidate : anchor->nodes) candidate->anchor.reset();
                impl_->anchors.erase(key);
            } else anchor->retirement=Impl::Anchor::Retirement::Detached;
        }
        if (error && key.kind == HookTargetKind::CodeAddress) {
            try { error->detail += " " + BuildHookAddressSpaceReport(key.primary); } catch (...) {}
        }
        impl_->Report(*error);
        return false;
    }
}

bool HookManager::CreatePointerHook(std::string owner, std::uint64_t generation, std::string label,
    TargetKey key, std::uint32_t count, void* detour, HookCreateInfo* info, HookOptions options, HookBackendError* error) {
    return CreateManagedHook(std::move(owner), generation, std::move(label), key, detour,
        [this, key, count]() -> std::unique_ptr<PhysicalHookStrategy> {
            if (key.kind == HookTargetKind::PointerSlot) return CreatePointerSlotStrategy(key.primary);
            if (key.kind == HookTargetKind::ObjectVTableSlot) return impl_->shadows.Create(key, count);
            return {};
        }, info, std::move(options), error);
}

bool HookManager::EnableHook(std::uint64_t id) noexcept {
    std::scoped_lock lock(impl_->mutex);
    auto* node = impl_->Find(id);
    if (!node || (node->gate.load(std::memory_order_acquire) & kStopping)) return false;
    node->gate.fetch_or(kEnabled, std::memory_order_release);
    Impl::Rebuild(*node->anchor); return true;
}
bool HookManager::DisableHook(std::uint64_t id) noexcept {
    std::scoped_lock lock(impl_->mutex);
    auto* node = impl_->Find(id);
    if (!node || node->removed) return false;
    node->gate.fetch_and(~kEnabled, std::memory_order_release);
    Impl::Rebuild(*node->anchor); return true;
}
bool HookManager::RefreshHook(std::uint64_t id) noexcept {
    std::scoped_lock lock(impl_->mutex);
    auto* node = impl_->Find(id);
    return node && !node->removed && node->anchor->strategy->Refresh(node->anchor->entry.code_address, nullptr);
}
HookRemoveResult HookManager::RemoveHook(std::uint64_t id, std::chrono::milliseconds timeout) noexcept {
    try {
        auto* node = impl_->Find(id);
        if (!node) return HookRemoveResult::NotFound;
        { std::scoped_lock lock(impl_->mutex); if (node->removed && !node->anchor) return HookRemoveResult::NotFound; }
        return impl_->Remove({node}, timeout, *this);
    } catch (...) { return HookRemoveResult::BackendFailure; }
}
bool HookManager::EnableOwner(std::string_view owner, std::uint64_t generation) noexcept {
    std::scoped_lock lock(impl_->mutex);
    bool found{};
    for (auto& node : impl_->storage) if (!node->removed && node->owner == owner && node->generation == generation) {
        if (node->gate.load(std::memory_order_acquire) & kStopping) continue;
        node->gate.fetch_or(kEnabled, std::memory_order_release);
        Impl::Rebuild(*node->anchor); found = true;
    }
    return found;
}
bool HookManager::DisableOwner(std::string_view owner, std::uint64_t generation) noexcept {
    std::scoped_lock lock(impl_->mutex);
    bool found{};
    for (auto& node : impl_->storage) if (!node->removed && node->owner == owner && node->generation == generation) {
        node->gate.fetch_and(~kEnabled, std::memory_order_release);
        Impl::Rebuild(*node->anchor); found = true;
    }
    return found;
}
bool HookManager::RemoveOwner(std::string_view owner, std::uint64_t generation, std::chrono::milliseconds timeout) noexcept {
    try {
        std::vector<Impl::Node*> nodes;
        {
            std::scoped_lock lock(impl_->mutex);
            for (auto& node : impl_->storage)
                if ((!node->removed || node->anchor) && node->owner == owner && node->generation == generation) nodes.push_back(node.get());
        }
        return impl_->Remove(nodes, timeout, *this, true) == HookRemoveResult::Removed;
    } catch (...) { return false; }
}
bool HookManager::OwnsHook(std::uint64_t id, const PluginScope* scope, std::uint64_t generation) const noexcept {
    const auto* node = impl_->Find(id);
    return node && node->scope_identity == scope && node->generation == generation &&
        !(node->gate.load(std::memory_order_acquire) & kStopping);
}
bool HookManager::TryEnterCallback(std::uint64_t id, const PluginScope* scope,
    std::uint64_t generation, std::uint64_t* callback_lease) noexcept {
    const PreserveLastError preserve_error;
    auto* node = impl_->Find(id);
    if (!node || (scope && (node->scope_identity != scope || node->generation != generation))) return false;
    try {
        auto& frames = g_active_hooks.Get();
        if (!frames) frames = std::make_shared<HookCallbackFrames>();
        auto& active = *frames;
        const CallbackFramesLock lock(active);
        if (active.depth == active.frames.size()) return false;
        auto state = node->gate.load(std::memory_order_relaxed);
        for (;;) {
            if (state & kStopping) return false;
            if (node->gate.compare_exchange_weak(state, state + 1, std::memory_order_acquire, std::memory_order_relaxed)) break;
        }
        if (!node->scope->TryEnterCallbackFast(node->generation)) { Impl::LeaveNode(*node); return false; }
        const auto ticket = callback_lease
            ? impl_->next_callback_lease.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
        active.frames[active.depth++] = {this, id, node->scope_identity, node, ticket};
        if (callback_lease) *callback_lease = ticket;
        return true;
    } catch (...) { return false; }
}
bool HookManager::LeaveCallback(std::uint64_t id, const PluginScope* scope) noexcept {
    const PreserveLastError preserve_error;
    auto* current = g_active_hooks.TryGet();
    if (!current || !*current) return false;
    auto& active = **current;
    Impl::Node* node{};
    {
        const CallbackFramesLock lock(active);
        if (!active.depth) return false;
        const auto& top = active.frames[active.depth - 1];
        if (top.manager != this || top.id != id || (scope && top.scope != scope)) return false;
        node = static_cast<Impl::Node*>(top.node);
        --active.depth;
    }
    node->scope->LeaveCallbackFast();
    Impl::LeaveNode(*node);
    return true;
}

bool HookManager::LeaveCallbackLease(std::uint64_t ticket, const PluginScope* scope) noexcept {
    const PreserveLastError preserve_error;
    auto* frames = g_active_hooks.TryGet();
    return frames && *frames && LeaveCallbackLease(**frames, this, ticket, scope);
}

bool HookManager::LeaveCallbackLease(HookCallbackFrames& active, const HookManager* manager,
                                    std::uint64_t ticket, const PluginScope* scope) noexcept {
    const PreserveLastError preserve_error;
    if (!ticket) return false;
    Impl::Node* node{};
    {
        const CallbackFramesLock lock(active);
        for (std::size_t index = active.depth; index; --index) {
            const auto& frame = active.frames[index - 1];
            if (frame.manager != manager || frame.callback_lease != ticket ||
                (scope && frame.scope != scope)) continue;
            node = static_cast<Impl::Node*>(frame.node);
            std::move(active.frames.begin() + index, active.frames.begin() + active.depth,
                      active.frames.begin() + index - 1);
            --active.depth;
            break;
        }
    }
    if (!node) return false;
    node->scope->LeaveCallbackFast();
    Impl::LeaveNode(*node);
    return true;
}

bool HookManager::IsCurrentThreadInCallbackLease(std::uint64_t ticket, const PluginScope* scope) const noexcept {
    const PreserveLastError preserve_error;
    const auto* frames = g_active_hooks.TryGet();
    if (!frames || !*frames || !ticket) return false;
    auto& active = **frames;
    const CallbackFramesLock lock(active);
    for (std::size_t index = active.depth; index; --index) {
        const auto& frame = active.frames[index - 1];
        if (frame.manager == this && frame.callback_lease == ticket && frame.scope == scope) return true;
    }
    return false;
}

bool HookManager::IsCurrentThreadInHook(std::uint64_t id, const PluginScope* scope) const noexcept {
    const PreserveLastError preserve_error;
    const auto* frames = g_active_hooks.TryGet();
    if (!frames || !*frames) return false;
    auto& active = **frames;
    const CallbackFramesLock lock(active);
    for (std::size_t i = active.depth; i; --i) {
        const auto& frame = active.frames[i - 1];
        if (frame.manager == this && frame.id == id && (!scope || frame.scope == scope)) return true;
    }
    return false;
}

HookManager::CallbackLease HookManager::AcquireCallback(std::uint64_t id) noexcept {
    const PreserveLastError preserve_error;
    std::uint64_t ticket{};
    return TryEnterCallback(id, nullptr, 0, &ticket)
        ? CallbackLease(this, ticket, *g_active_hooks.TryGet()) : CallbackLease{};
}

HookManager::CallbackLease::CallbackLease(const HookManager* manager, std::uint64_t ticket,
                                          std::shared_ptr<HookCallbackFrames> frames) noexcept
    : manager_(manager), ticket_(ticket), frames_(std::move(frames)) {}
HookManager::CallbackLease::CallbackLease(PluginScope::CallbackLease lease) noexcept
    : scope_lease_(std::move(lease)) {}

void HookManager::CallbackLease::Reset() noexcept {
    if (frames_) {
        HookManager::LeaveCallbackLease(*frames_, manager_, ticket_, nullptr);
        frames_.reset();
    }
    scope_lease_ = {};
}
HookManager::CallbackLease::~CallbackLease() { Reset(); }
HookManager::CallbackLease::CallbackLease(CallbackLease&& other) noexcept = default;
HookManager::CallbackLease& HookManager::CallbackLease::operator=(CallbackLease&& other) noexcept {
    if (this != &other) {
        Reset();
        manager_ = other.manager_;
        ticket_ = other.ticket_;
        frames_ = std::move(other.frames_);
        scope_lease_ = std::move(other.scope_lease_);
    }
    return *this;
}
std::optional<HookRecordView> HookManager::State(std::uint64_t id) const {
    std::scoped_lock lock(impl_->mutex);
    const auto* node = impl_->Find(id);
    return node && !node->removed ? std::optional(impl_->View(*node)) : std::nullopt;
}
std::vector<HookRecordView> HookManager::Snapshot() const {
    std::vector<HookRecordView> result;
    std::scoped_lock lock(impl_->mutex);
    for (const auto& node : impl_->storage) if (!node->removed) result.push_back(impl_->View(*node));
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        if (a.target != b.target) return std::less<void*>{}(a.target, b.target);
        if (a.priority != b.priority) return a.priority > b.priority;
        if (a.owner != b.owner) return a.owner < b.owner;
        return a.label < b.label;
    });
    return result;
}
std::optional<HookAnchorInfo> HookManager::FindAnchorInfo(TargetKey key) const noexcept {
    std::scoped_lock lock(impl_->mutex);
    const auto found = impl_->anchors.find(key);
    if (found == impl_->anchors.end() || found->second->retirement != Impl::Anchor::Retirement::Active) return {};
    return HookAnchorInfo{reinterpret_cast<std::uintptr_t>(found->second->entry.code_address), found->second->raw};
}
bool HookManager::HasCodeAnchor(std::uintptr_t address) const noexcept {
    return FindAnchorInfo({HookTargetKind::CodeAddress, address}).has_value();
}
bool HookManager::OwnsStubAddress(std::uintptr_t address) const noexcept {
    std::scoped_lock lock(impl_->mutex);
    return impl_->pool.OwnsCodeAddress(reinterpret_cast<void*>(address));
}
bool HookManager::ReadOriginalBytes(std::uintptr_t address, void* out, std::size_t size) const noexcept {
    if (!impl_->MayOverlapHook(address, size)) {
        if (!ReadHookMemory(address, out, size)) return false;
        // An attach can widen the interval while the unmodified read is in flight.
        if (!impl_->MayOverlapHook(address, size)) return true;
    }
    std::scoped_lock lock(impl_->mutex);
    if (!ReadHookMemory(address, out, size)) return false;
    for (const auto& [key, anchor] : impl_->anchors) {
        if (key.kind == HookTargetKind::CodeAddress &&
            (anchor->retirement == Impl::Anchor::Retirement::Active || anchor->retirement == Impl::Anchor::Retirement::Stopping))
            if (const auto* original = anchor->strategy->OriginalBytes()) original->ReadOverlay(address, out, size);
    }
    return true;
}

std::vector<std::uintptr_t> HookManager::FindMatchingHookedAnchors(
    std::uintptr_t section_begin, std::size_t section_size,
    std::span<const std::uint8_t> bytes, std::span<const std::uint8_t> mask) const {
    std::vector<std::uintptr_t> matches;
    if (bytes.empty() || bytes.size() > section_size || mask.size() != bytes.size() ||
        section_size > (std::numeric_limits<std::uintptr_t>::max)() - section_begin) return matches;
    const auto section_end = section_begin + section_size;
    const auto margin = bytes.size() - 1;
    std::scoped_lock lock(impl_->mutex);
    for (const auto& [key, anchor] : impl_->anchors) {
        if (key.kind != HookTargetKind::CodeAddress ||
            (anchor->retirement != Impl::Anchor::Retirement::Active &&
             anchor->retirement != Impl::Anchor::Retirement::Stopping)) continue;
        const auto* original = anchor->strategy->OriginalBytes();
        if (!original || !original->PatchedSize()) continue;
        const auto patch_begin = original->PatchedAddress();
        const auto patch_end = patch_begin + original->PatchedSize();
        if (patch_begin >= section_end || patch_end <= section_begin) continue;
        const auto begin = (std::max)(section_begin, patch_begin > margin ? patch_begin - margin : 0);
        const auto end = patch_end > (std::numeric_limits<std::uintptr_t>::max)() - margin
            ? section_end : (std::min)(section_end, patch_end + margin);
        if (end - begin < bytes.size()) continue;
        std::vector<std::uint8_t> window(end - begin);
        if (!ReadHookMemory(begin, window.data(), window.size())) continue;
        // Another nearby anchor can overlap this small window as well.
        for (const auto& [other_key, other_anchor] : impl_->anchors) {
            if (other_key.kind != HookTargetKind::CodeAddress ||
                (other_anchor->retirement != Impl::Anchor::Retirement::Active &&
                 other_anchor->retirement != Impl::Anchor::Retirement::Stopping)) continue;
            if (const auto* saved = other_anchor->strategy->OriginalBytes())
                saved->ReadOverlay(begin, window.data(), window.size());
        }
        for (std::size_t offset = 0; offset <= window.size() - bytes.size(); ++offset) {
            const auto candidate = begin + offset;
            if (candidate >= patch_end || candidate + bytes.size() <= patch_begin) continue;
            bool equal = true;
            for (std::size_t i = 0; i < bytes.size(); ++i)
                if ((window[offset + i] & mask[i]) != (bytes[i] & mask[i])) { equal = false; break; }
            if (equal) matches.push_back(candidate);
        }
    }
    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    return matches;
}

std::vector<std::uintptr_t> HookManager::FindMatchingHookedAnchors(
    std::uintptr_t section_begin, std::size_t section_size, std::string_view pattern) const {
    std::vector<std::uint8_t> bytes, mask;
    auto hex = [](char value) noexcept -> int {
        if (value >= '0' && value <= '9') return value - '0';
        if (value >= 'a' && value <= 'f') return value - 'a' + 10;
        if (value >= 'A' && value <= 'F') return value - 'A' + 10;
        return -1;
    };
    for (std::size_t cursor = 0; cursor < pattern.size();) {
        while (cursor < pattern.size() && (pattern[cursor] == ' ' || pattern[cursor] == '\t' ||
            pattern[cursor] == '\r' || pattern[cursor] == '\n')) ++cursor;
        if (cursor == pattern.size()) break;
        const auto start = cursor;
        while (cursor < pattern.size() && pattern[cursor] != ' ' && pattern[cursor] != '\t' &&
            pattern[cursor] != '\r' && pattern[cursor] != '\n') ++cursor;
        const auto token = pattern.substr(start, cursor - start);
        if (token == "?" || token == "??") { bytes.push_back(0); mask.push_back(0); }
        else {
            if (token.size() != 2 || (token[0] != '?' && hex(token[0]) < 0) ||
                (token[1] != '?' && hex(token[1]) < 0)) return {};
            const auto high = token[0] == '?' ? 0 : hex(token[0]);
            const auto low = token[1] == '?' ? 0 : hex(token[1]);
            bytes.push_back(static_cast<std::uint8_t>((high << 4) | low));
            mask.push_back(static_cast<std::uint8_t>((token[0] == '?' ? 0 : 0xF0) |
                (token[1] == '?' ? 0 : 0x0F)));
        }
    }
    return FindMatchingHookedAnchors(section_begin, section_size, bytes, mask);
}

void HookManager::SetErrorReporter(std::function<void(const HookBackendError&)> reporter) {
    std::scoped_lock lock(impl_->mutex);
    impl_->reporter = std::move(reporter);
}

bool HookManager::Create(std::string owner, std::uint64_t generation, std::string label,
    void* target, void* detour, void** original, std::int32_t priority, bool follow_jmp, std::uint64_t* id) {
    if (!original) return false;
    HookCreateInfo info;
    HookOptions options;
    options.priority = priority;
    options.follow_jmp = follow_jmp;
    const bool ok = CreateHook(std::move(owner), generation, std::move(label), target, detour, &info, std::move(options));
    *original = reinterpret_cast<void*>(info.original);
    if (id) *id = info.id;
    return ok;
}
bool HookManager::Enable(std::string_view owner, std::uint64_t generation, void* target) noexcept {
    std::uint64_t id;
    { std::scoped_lock lock(impl_->mutex); id = impl_->FindOwner(owner, generation, target); }
    return EnableHook(id);
}
bool HookManager::Refresh(std::string_view owner, std::uint64_t generation, void* target) noexcept {
    std::uint64_t id;
    { std::scoped_lock lock(impl_->mutex); id = impl_->FindOwner(owner, generation, target); }
    return RefreshHook(id);
}
bool HookManager::Remove(std::string_view owner, std::uint64_t generation, void* target, std::chrono::milliseconds timeout) noexcept {
    std::uint64_t id;
    { std::scoped_lock lock(impl_->mutex); id = impl_->FindOwner(owner, generation, target, true); }
    return RemoveHook(id, timeout) == HookRemoveResult::Removed;
}
HookManager::CallbackLease HookManager::AcquireCallback(std::string_view owner, std::uint64_t generation) noexcept {
    const PreserveLastError preserve_error;
    const auto scope = FindOwnerScope(owner, generation);
    return scope ? CallbackLease(scope->AcquireCallback(generation)) : CallbackLease{};
}
HookManager::CallbackLease HookManager::AcquireCallback(std::string_view owner, std::uint64_t generation, void* target) noexcept {
    if (!target) return AcquireCallback(owner, generation);
    const PreserveLastError preserve_error;
    std::uint64_t id;
    { std::scoped_lock lock(impl_->mutex); id = impl_->FindOwner(owner, generation, target); }
    return AcquireCallback(id);
}
std::shared_ptr<PluginScope> HookManager::FindOwnerScope(std::string_view owner, std::uint64_t generation) const noexcept {
    std::scoped_lock lock(impl_->mutex);
    const auto* node = impl_->Find(impl_->FindOwner(owner, generation));
    return node ? node->scope : nullptr;
}
ABC_NAMESPACE_END
