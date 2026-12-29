#include <abc/brand_config.hpp>
#include "abc/plugin_runtime.hpp"

#include <Windows.h>

#include <algorithm>
#include <stdexcept>
#include <thread>
#include <utility>

ABC_NAMESPACE_BEGIN

PluginRuntime::PluginRuntime(
    std::string id, std::shared_ptr<ResourceLedger> ledger,
    std::chrono::milliseconds callback_timeout)
    : id_(std::move(id)), ledger_(std::move(ledger)), callback_timeout_(callback_timeout) {}

PluginRuntime::~PluginRuntime() {
    try { static_cast<void>(Stop()); }
    catch (...) {
        if (module_) quarantined_.push_back({module_, scope_});
    }
    // A timed-out generation can still have plugin code and callback return
    // frames on another thread. Retain its complete ownership until process exit.
    if (!quarantined_.empty()) {
        static_cast<void>(new std::vector<QuarantinedGeneration>(std::move(quarantined_)));
    }
}

void PluginRuntime::SetFailure(PluginRuntimeState state, std::string message) noexcept {
    std::scoped_lock lock(mutex_);
    // A callback already in flight can fail after the stop barrier timed out.
    // That failure must not make a quarantined module eligible for activation.
    if (state_ == PluginRuntimeState::Stopping || state_ == PluginRuntimeState::Quarantined) return;
    // Service callbacks also enter through the scope, independently of Draw and Update.
    if (scope_) scope_->FreezeCallbackSources();
    state_ = state;
    last_error_ = std::move(message);
}

bool PluginRuntime::Activate(Factory factory) {
    return factory && ChangeModule(false, std::move(factory));
}

bool PluginRuntime::Reload(Factory factory) {
    return factory && ChangeModule(true, std::move(factory));
}

bool PluginRuntime::Stop() { return ChangeModule(true, {}); }

bool PluginRuntime::ChangeModule(bool stop_current, Factory factory) {
    // Keep the stop and activation of a reload indivisible. Never wait on a
    // second transition from plugin code, including the stop callback itself.
    if (changing_module_.test_and_set(std::memory_order_acquire)) return false;
    struct Release final {
        std::atomic_flag& flag;
        ~Release() { flag.clear(std::memory_order_release); }
    } release{changing_module_};

    if (stop_current && !StopCurrent()) return false;
    if (!factory) return true;
    {
        std::scoped_lock lock(mutex_);
        if (module_ || state_ == PluginRuntimeState::Quarantined) return false;
    }
    std::shared_ptr<PluginModule> module;
    try { module = factory(); } catch (...) {
        SetFailure(PluginRuntimeState::Faulted, "module factory raised an exception");
        return false;
    }
    if (!module) {
        SetFailure(PluginRuntimeState::Faulted, "module factory returned no module");
        return false;
    }
    try {
        if (!module->Prepare()) {
            SetFailure(PluginRuntimeState::Faulted, "module validation failed");
            return false;
        }
    } catch (...) {
        SetFailure(PluginRuntimeState::Faulted, "module validation raised an exception");
        return false;
    }
    std::shared_ptr<PluginScope> scope;
    {
        std::scoped_lock lock(mutex_);
        if (module_) return false;
        state_ = PluginRuntimeState::Validated;
        scope = std::make_shared<PluginScope>(ledger_, id_, ++generation_);
        state_ = PluginRuntimeState::Shadowed;
    }
    try {
        if (!module->Load(scope)) throw std::runtime_error("module load returned failure");
        {
            std::scoped_lock lock(mutex_);
            state_ = PluginRuntimeState::Loaded;
        }
        {
            std::scoped_lock lock(mutex_);
            state_ = PluginRuntimeState::Starting;
        }
        if (!module->Start()) throw std::runtime_error("module start returned failure");
    } catch (const std::exception& error) {
        return RollbackActivation(module, scope, error.what());
    } catch (...) {
        return RollbackActivation(module, scope, "module activation raised an exception");
    }
    {
        std::scoped_lock lock(mutex_);
        module_ = std::move(module);
        scope_ = std::move(scope);
        state_ = PluginRuntimeState::Running;
        last_error_.clear();
    }
    return true;
}

void PluginRuntime::Quarantine(const std::shared_ptr<PluginModule>& module,
    const std::shared_ptr<PluginScope>& scope, std::string message) {
    std::scoped_lock lock(mutex_);
    quarantined_.push_back({module, scope});
    module_.reset();
    scope_.reset();
    state_ = PluginRuntimeState::Quarantined;
    last_error_ = std::move(message);
}

bool PluginRuntime::RollbackActivation(const std::shared_ptr<PluginModule>& module,
    const std::shared_ptr<PluginScope>& scope, std::string message) {
    scope->FreezeCallbackSources();
    if (!scope->BeginStop(callback_timeout_)) {
        Quarantine(module, scope, "activation callback barrier timed out: " + message);
        return false;
    }
    // Rollback has no Stop callback to preserve tasks for. Release child
    // tasks before their providers in the ledger's reverse registration order.
    scope->RevokeAll();
    if (!scope->BeginStop(callback_timeout_)) {
        Quarantine(module, scope, "activation final callback barrier timed out: " + message);
        return false;
    }
    module->Unload();
    SetFailure(PluginRuntimeState::Faulted, std::move(message));
    return false;
}

bool PluginRuntime::StopCurrent() {
    std::shared_ptr<PluginModule> module;
    std::shared_ptr<PluginScope> scope;
    std::uint64_t generation{};
    {
        std::scoped_lock lock(mutex_);
        if (!module_) {
            if (state_ != PluginRuntimeState::Quarantined) state_ = PluginRuntimeState::Unloaded;
            return state_ != PluginRuntimeState::Quarantined;
        }
        state_ = PluginRuntimeState::Stopping;
        module = module_;
        scope = scope_;
        generation = generation_;
    }
    // An admitted callback can still use its textures and UI until it returns.
    // Drain it before releasing those resources, keeping tasks through Stop.
    scope->FreezeCallbackSources();
    if (!scope->BeginStop(callback_timeout_)) {
        Quarantine(module, scope, "callback barrier timed out");
        return false;
    }
    scope->RevokeAllExcept(PluginResourceKind::Task);

    auto lifecycle_lease = scope->AcquireLifecycleLease(generation);
    if (!lifecycle_lease) {
        Quarantine(module, scope, "lifecycle lease unavailable");
        return false;
    }

    // Stop can return while thread exit callbacks still use the module.
    // Bound the entire wait, just as PluginManager does for on_stop.
    auto stopped = std::make_shared<bool>(false);
    std::thread stop_thread([module, lease = std::move(lifecycle_lease), stopped] {
        try {
            module->Stop();
            *stopped = true;
        } catch (...) {}
    });
    const DWORD wait_ms = callback_timeout_ == std::chrono::milliseconds::max() ? INFINITE :
        static_cast<DWORD>(std::clamp<std::int64_t>(callback_timeout_.count(), 0, INFINITE - 1));
    const DWORD waited = WaitForSingleObject(stop_thread.native_handle(), wait_ms);
    if (waited != WAIT_OBJECT_0) {
        stop_thread.detach();
        Quarantine(module, scope, waited == WAIT_TIMEOUT ? "plugin stop timed out" : "plugin stop thread wait failed");
        return false;
    }
    stop_thread.join();
    if (!*stopped) {
        Quarantine(module, scope, "plugin stop raised an exception");
        return false;
    }
    scope->RevokeAll();
    if (!scope->BeginStop(callback_timeout_)) {
        Quarantine(module, scope, "final callback barrier timed out");
        return false;
    }
    module->Unload();
    {
        std::scoped_lock lock(mutex_);
        module_.reset();
        scope_.reset();
        state_ = PluginRuntimeState::Unloaded;
        last_error_.clear();
    }
    return true;
}

void PluginRuntime::Update(double delta_seconds) noexcept {
    std::shared_ptr<PluginModule> module;
    std::shared_ptr<PluginScope> scope;
    std::uint64_t generation{};
    {
        std::scoped_lock lock(mutex_);
        if (state_ != PluginRuntimeState::Running) return;
        module = module_;
        scope = scope_;
        generation = generation_;
    }
    auto lease = scope->AcquireCallback(generation);
    if (!lease) return;
    try { module->Update(delta_seconds); }
    catch (...) { SetFailure(PluginRuntimeState::Faulted, "update callback raised an exception"); }
}

void PluginRuntime::Draw() noexcept {
    std::shared_ptr<PluginModule> module;
    std::shared_ptr<PluginScope> scope;
    std::uint64_t generation{};
    {
        std::scoped_lock lock(mutex_);
        if (state_ != PluginRuntimeState::Running) return;
        module = module_;
        scope = scope_;
        generation = generation_;
    }
    auto lease = scope->AcquireCallback(generation);
    if (!lease) return;
    try { module->Draw(); }
    catch (...) { SetFailure(PluginRuntimeState::Faulted, "draw callback raised an exception"); }
}

PluginRuntimeSnapshot PluginRuntime::Snapshot() const {
    std::scoped_lock lock(mutex_);
    std::size_t resources = scope_ ? scope_->Resources().size() : 0;
    for (const auto& generation : quarantined_) {
        if (generation.scope) resources += generation.scope->Resources().size();
    }
    return {id_, state_, generation_, last_error_,
        resources, quarantined_.size()};
}

std::shared_ptr<PluginScope> PluginRuntime::Scope() const {
    std::scoped_lock lock(mutex_);
    return scope_;
}

ABC_NAMESPACE_END
