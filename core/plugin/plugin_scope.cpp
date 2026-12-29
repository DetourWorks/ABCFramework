#include <abc/brand_config.hpp>
#include "abc/plugin_scope.hpp"

#include <algorithm>
#include <new>
#include <utility>

ABC_NAMESPACE_BEGIN

const char* PluginResourceKindName(PluginResourceKind kind) noexcept {
    switch (kind) {
        case PluginResourceKind::Config: return "config";
        case PluginResourceKind::Subscription: return "subscription";
        case PluginResourceKind::Task: return "task";
        case PluginResourceKind::Ui: return "ui";
        case PluginResourceKind::Hook: return "hook";
        case PluginResourceKind::Patch: return "patch";
        case PluginResourceKind::Texture: return "texture";
        case PluginResourceKind::Ipc: return "ipc";
        case PluginResourceKind::Command: return "command";
        case PluginResourceKind::Window: return "window";
        case PluginResourceKind::Font: return "font";
        case PluginResourceKind::Input: return "input";
        case PluginResourceKind::Notification: return "notification";
        case PluginResourceKind::Diagnostics: return "diagnostics";
        case PluginResourceKind::Json: return "json";
#ifdef ABC_SCENE_ALIAS
        case PluginResourceKind::Scene: return ABC_SCENE_LABEL;
        case PluginResourceKind::RuntimeSubscription: return ABC_SUBSCRIPTION_LABEL;
        case PluginResourceKind::MotionControl: return ABC_MOTION_LABEL;
#else
        case PluginResourceKind::Scene: return "scene";
        case PluginResourceKind::RuntimeSubscription: return "runtime-subscription";
        case PluginResourceKind::MotionControl: return "motion-control";
#endif
        case PluginResourceKind::Web: return "web";
        case PluginResourceKind::GameStopCleanup: return "game-stop-cleanup";
        case PluginResourceKind::CameraControl: return "camera-control";
        case PluginResourceKind::MenuItem: return "menu-item";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// ResourceLedger
// ---------------------------------------------------------------------------

std::uint64_t ResourceLedger::Register(
    std::string owner, std::uint64_t generation,
    PluginResourceKind kind, std::string label, Revoker revoker) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::uint64_t token = next_token_++;
    Entry entry;
    entry.record.token = token;
    entry.record.owner = std::move(owner);
    entry.record.generation = generation;
    entry.record.kind = kind;
    entry.record.label = std::move(label);
    entry.revoker = std::move(revoker);
    entries_.emplace(token, std::move(entry));
    return token;
}

bool ResourceLedger::Release(std::uint64_t token) noexcept {
    return ReleaseMatching(token, std::nullopt, 0);
}

bool ResourceLedger::ReleaseOwned(
    std::string_view owner, std::uint64_t generation, std::uint64_t token) noexcept {
    return ReleaseMatching(token, owner, generation);
}

bool ResourceLedger::ReleaseMatching(
    std::uint64_t token, std::optional<std::string_view> owner,
    std::uint64_t generation) noexcept {
    Entry entry;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(token);
        if (it == entries_.end() || (owner &&
            (it->second.record.owner != *owner || it->second.record.generation != generation))) {
            return false;
        }
        entry = std::move(it->second);
        entries_.erase(it);
    }
    // The revoker runs OUTSIDE the lock on purpose: a revoker typically unregisters a
    // hook or frees a texture, and doing that while holding the ledger mutex would
    // make any re-entrant registration (a revoker that cleans up two things) deadlock.
    if (entry.revoker) {
        try { entry.revoker(); } catch (...) {}
    }
    return true;
}

std::size_t ResourceLedger::Revoke(std::string_view owner, std::uint64_t generation) noexcept {
    return RevokeMatching(owner, generation, std::nullopt);
}

std::size_t ResourceLedger::RevokeExcept(
    std::string_view owner, std::uint64_t generation,
    PluginResourceKind preserved_kind) noexcept {
    return RevokeMatching(owner, generation, preserved_kind);
}

std::size_t ResourceLedger::RevokeMatching(
    std::string_view owner, std::uint64_t generation,
    std::optional<PluginResourceKind> preserved_kind) noexcept {
    std::vector<Entry> revoked;
    {
        std::unique_lock lock(mutex_);
        const auto matches = [&](const auto& item) {
            const auto& record = item.second.record;
            return record.owner == owner && record.generation == generation &&
                   (!preserved_kind || record.kind != *preserved_kind);
        };
        // Allocate before detaching anything, so even a failed allocation leaves
        // the entire reverse registration order available for teardown.
        try {
            revoked.reserve(std::count_if(entries_.begin(), entries_.end(), matches));
        } catch (const std::bad_alloc&) {
            std::size_t count = 0;
            auto before = next_token_;
            for (;;) {
                std::uint64_t newest = 0;
                for (const auto& item : entries_) {
                    if (item.first < before && item.first > newest && matches(item)) newest = item.first;
                }
                if (!newest) return count;
                before = newest;
                lock.unlock();
                if (Release(newest)) ++count;
                lock.lock();
            }
        }
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (matches(*it)) {
                revoked.push_back(std::move(it->second));
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
    }
    // Tokens are assigned at registration, so descending order tears down children
    // before resources they depend on. Hash-table iteration has no lifecycle order.
    std::sort(revoked.begin(), revoked.end(), [](const Entry& left, const Entry& right) {
        return left.record.token > right.record.token;
    });
    for (Entry& entry : revoked) {
        if (entry.revoker) {
            try { entry.revoker(); } catch (...) {}
        }
    }
    return revoked.size();
}

std::vector<PluginResourceRecord> ResourceLedger::Snapshot(
    std::optional<std::string_view> owner) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<PluginResourceRecord> out;
    out.reserve(entries_.size());
    for (const auto& [token, entry] : entries_) {
        (void)token;
        if (owner.has_value() && entry.record.owner != *owner) {
            continue;
        }
        out.push_back(entry.record);
    }
    // Deterministic order: without this, "what does this plugin still hold?" differs
    // between runs and a leak report is not reproducible.
    std::sort(out.begin(), out.end(), [](const PluginResourceRecord& a,
                                         const PluginResourceRecord& b) {
        return a.token < b.token;
    });
    return out;
}

// ---------------------------------------------------------------------------
// PluginScope
// ---------------------------------------------------------------------------

struct PluginScope::BarrierState {
    static constexpr std::uint64_t kFrozen = 1ull << 63;
    static constexpr std::uint64_t kLifecycle = 1ull << 62;
    static constexpr std::uint64_t kCount = kLifecycle - 1;
    std::atomic<std::uint64_t> state{0};
    std::mutex mutex;
    std::condition_variable cv;

    bool Enter(bool lifecycle) noexcept {
        auto value = state.load(std::memory_order_relaxed);
        for (;;) {
            if (lifecycle ? !(value & kLifecycle) : (value & kFrozen)) return false;
            if (state.compare_exchange_weak(value, value + 1,
                    std::memory_order_acquire, std::memory_order_relaxed)) return true;
        }
    }
    void Leave() noexcept {
        const auto after = state.fetch_sub(1, std::memory_order_release) - 1;
        if ((after & kFrozen) && !(after & kCount)) {
            // Pair with the wait predicate to avoid a lost final notification.
            std::scoped_lock lock(mutex);
            cv.notify_all();
        }
    }
};

PluginScope::CallbackLease::~CallbackLease() { Reset(); }

PluginScope::CallbackLease::CallbackLease(CallbackLease&& other) noexcept
    : state_(std::move(other.state_)) {}

PluginScope::CallbackLease& PluginScope::CallbackLease::operator=(
    CallbackLease&& other) noexcept {
    if (this != &other) {
        Reset();
        state_ = std::move(other.state_);
    }
    return *this;
}

void PluginScope::CallbackLease::Reset() noexcept {
    if (!state_) {
        return;
    }
    state_->Leave();
    state_.reset();
}

PluginScope::PluginScope(
    std::shared_ptr<ResourceLedger> ledger, std::string owner, std::uint64_t generation)
    : ledger_(std::move(ledger)),
      owner_(std::move(owner)),
      generation_(generation),
      barrier_(std::make_shared<BarrierState>()) {}

std::uint64_t PluginScope::Register(
    PluginResourceKind kind, std::string label, ResourceLedger::Revoker revoker) {
    if (!ledger_) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(barrier_->mutex);
    if (barrier_->state.load(std::memory_order_acquire) & BarrierState::kFrozen) return 0;
    return ledger_->Register(owner_, generation_, kind, std::move(label), std::move(revoker));
}

bool PluginScope::Release(std::uint64_t token) noexcept {
    if (!ledger_ || token == 0) {
        return false;
    }
    return ledger_->ReleaseOwned(owner_, generation_, token);
}

PluginScope::CallbackLease PluginScope::AcquireCallback(std::uint64_t generation) noexcept {
    if (!TryEnterCallbackFast(generation)) return {};
    return CallbackLease(barrier_);
}

bool PluginScope::TryEnterCallbackFast(std::uint64_t generation) noexcept {
    return generation == generation_ && barrier_ && barrier_->Enter(false);
}

void PluginScope::LeaveCallbackFast() noexcept { barrier_->Leave(); }

bool PluginScope::FreezeCallbackSources() noexcept {
    if (!barrier_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(barrier_->mutex);
    barrier_->state.fetch_or(BarrierState::kFrozen, std::memory_order_acq_rel);
    return true;
}

PluginScope::CallbackLease PluginScope::AcquireLifecycleLease(std::uint64_t generation) noexcept {
    if (!barrier_ || generation != generation_) {
        return {};
    }
    if (!barrier_->Enter(true)) return {};
    return CallbackLease(barrier_);
}

bool PluginScope::BeginStop(std::chrono::milliseconds timeout) noexcept {
    if (!barrier_) {
        return false;
    }
    std::unique_lock<std::mutex> lock(barrier_->mutex);
    barrier_->state.fetch_or(BarrierState::kFrozen, std::memory_order_acq_rel);
    bool drained{};
    if (timeout == std::chrono::milliseconds::max()) {
        barrier_->cv.wait(lock, [this] {
            return !(barrier_->state.load(std::memory_order_acquire) & BarrierState::kCount);
        });
        drained = true;
    } else {
        drained = barrier_->cv.wait_for(
            lock, timeout, [this] {
                return !(barrier_->state.load(std::memory_order_acquire) & BarrierState::kCount);
            });
    }
    if (drained) barrier_->state.fetch_or(BarrierState::kLifecycle, std::memory_order_release);
    return drained;
}

std::size_t PluginScope::RevokeAllExcept(PluginResourceKind preserved_kind) noexcept {
    if (!ledger_) {
        return 0;
    }
    return ledger_->RevokeExcept(owner_, generation_, preserved_kind);
}

std::size_t PluginScope::RevokeAll() noexcept {
    if (!ledger_) {
        return 0;
    }
    return ledger_->Revoke(owner_, generation_);
}

std::vector<PluginResourceRecord> PluginScope::Resources() const {
    if (!ledger_) {
        return {};
    }
    auto resources = ledger_->Snapshot(owner_);
    resources.erase(std::remove_if(resources.begin(), resources.end(), [this](const auto& record) {
        return record.generation != generation_;
    }), resources.end());
    return resources;
}

PluginScopeSnapshot PluginScope::Snapshot() const {
    PluginScopeSnapshot out;
    out.owner = owner_;
    out.generation = generation_;
    if (barrier_) {
        const auto value = barrier_->state.load(std::memory_order_acquire);
        out.accepting_callbacks = !(value & BarrierState::kFrozen);
        out.in_flight_callbacks = value & BarrierState::kCount;
        out.lifecycle_allowed = (value & BarrierState::kLifecycle) != 0;
    }
    if (ledger_) {
        out.resources = Resources().size();
    }
    return out;
}

std::size_t PluginScope::InFlightCallbacks() const noexcept {
    if (!barrier_) {
        return 0;
    }
    return barrier_->state.load(std::memory_order_acquire) & BarrierState::kCount;
}

bool PluginScope::SourcesFrozen() const noexcept {
    if (!barrier_) {
        return false;
    }
    return (barrier_->state.load(std::memory_order_acquire) & BarrierState::kFrozen) != 0;
}

ABC_NAMESPACE_END
