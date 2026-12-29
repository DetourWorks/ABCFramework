#include <abc/brand_config.hpp>
#include "abc/runtime_session.hpp"

#include "abc/service_graph.hpp"
#include "service_wait_pump.hpp"

#include <Windows.h>

#include <atomic>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace {

std::atomic_uint64_t g_next_generation{1};

ExecutionDomain DomainForAffinity(ServiceAffinity affinity) noexcept {
    switch (affinity) {
        case ServiceAffinity::Lifecycle: return ExecutionDomain::Lifecycle;
        case ServiceAffinity::Game: return ExecutionDomain::Game;
        case ServiceAffinity::Render: return ExecutionDomain::Render;
        default: return ExecutionDomain::Worker;
    }
}

DWORD ExceptionError() noexcept {
    try {
        throw;
    } catch (const std::bad_alloc&) {
        return ERROR_NOT_ENOUGH_MEMORY;
    } catch (const std::system_error& error) {
        if (error.code().category() == std::system_category() && error.code().value() > 0) {
            return static_cast<DWORD>(error.code().value());
        }
        return ERROR_GEN_FAILURE;
    } catch (...) {
        return ERROR_UNHANDLED_EXCEPTION;
    }
}

}  // namespace

class RuntimeSession::Impl final {
public:
    Impl(RuntimeStartContext start_context, RuntimeSessionOptions options)
        : start_context_(std::move(start_context)),
          options_(std::move(options)),
          dispatchers_(options_.dispatcher_options),
          generation_(g_next_generation.fetch_add(1)) {
        if (options_.services != nullptr) {
            options_.services->SetAffinityExecutors({
                [this](
                    ServiceAffinity affinity,
                    std::function<DWORD(std::stop_token)> callback,
                    std::stop_token stop_token) -> DWORD {
                    if (!callback) return ERROR_INVALID_FUNCTION;
                    if (affinity == ServiceAffinity::Any) {
                        return callback(stop_token);
                    }
                    const ExecutionDomain domain = DomainForAffinity(affinity);
                    if (domain == ExecutionDomain::Lifecycle) dispatchers_.PumpBeforeLifecycleCallback();
                    DWORD result = ERROR_SUCCESS;
                    const DWORD invoke_result = dispatchers_.InvokeWithPolicy(
                        domain,
                        [callback = std::move(callback), stop_token, &result] {
                            result = callback(stop_token);
                        },
                        std::chrono::seconds(30), InvocationTimeoutPolicy::WaitForRunning);
                    return invoke_result == ERROR_SUCCESS ? result : invoke_result;
                },
                [this](ServiceAffinity affinity, std::function<void()> callback) {
                    if (!callback) return;
                    if (affinity == ServiceAffinity::Any) {
                        callback();
                        return;
                    }
                    const ExecutionDomain domain = DomainForAffinity(affinity);
                    if (domain == ExecutionDomain::Lifecycle) dispatchers_.PumpBeforeLifecycleCallback();
                    const DWORD result = dispatchers_.InvokeWithPolicy(
                        domain, std::move(callback), std::chrono::seconds(30),
                        InvocationTimeoutPolicy::WaitForRunning);
                    if (result != ERROR_SUCCESS) {
                        throw std::system_error(
                            static_cast<int>(result), std::system_category());
                    }
                }});
        }
        if (start_context_.external_stop_event == nullptr) return;
        if (!DuplicateHandle(
                GetCurrentProcess(), start_context_.external_stop_event,
                GetCurrentProcess(), &external_stop_event_, SYNCHRONIZE, FALSE, 0)) {
            initialization_error_ = GetLastError();
            start_context_.external_stop_event = nullptr;
        } else {
            start_context_.external_stop_event = external_stop_event_;
        }
    }

    ~Impl() {
        RequestStop();
        Join();
        if (external_stop_event_ != nullptr) CloseHandle(external_stop_event_);
    }

    DWORD Start() noexcept {
        std::unique_lock start_lock(start_mutex_);
        bool cancelled_before_start{};
        {
            std::scoped_lock state_lock(state_mutex_);
            if (stop_requested_.load() &&
                (state_.load() == abi::kRuntimeStateDormant ||
                 state_.load() == abi::kRuntimeStateStopRequested)) {
                last_error_.store(ERROR_CANCELLED);
                cancelled_before_start = true;
            } else if (state_.load() != abi::kRuntimeStateDormant) {
                return ERROR_ALREADY_INITIALIZED;
            } else if (initialization_error_ == ERROR_SUCCESS) {
                state_.store(abi::kRuntimeStateBootstrapping);
            }
        }
        if (cancelled_before_start) {
            // No lifecycle thread will run teardown, so close synchronous
            // invocations here before publishing Stopped.
            dispatchers_.RequestStop();
            start_lock.unlock();
            SetState(abi::kRuntimeStateStopped);
            return ERROR_CANCELLED;
        }
        if (initialization_error_ != ERROR_SUCCESS) {
            stop_requested_.store(true);
            dispatchers_.RequestStop();
            last_error_.store(initialization_error_);
            start_lock.unlock();
            SetState(abi::kRuntimeStateStopped);
            return initialization_error_;
        }

        state_condition_.notify_all();
        try {
            if (external_stop_event_ != nullptr) {
                external_stop_thread_ = std::jthread(
                    [this](std::stop_token stop_token) { MonitorExternalStop(stop_token); });
            }
            lifecycle_thread_ = std::jthread([this](std::stop_token) {
                Lifecycle(lifecycle_stop_source_.get_token());
            });
        } catch (...) {
            const DWORD error = ExceptionError();
            stop_requested_.store(true);
            lifecycle_stop_source_.request_stop();
            dispatchers_.RequestStop();
            StopExternalMonitor();
            last_error_.store(error);
            start_lock.unlock();
            SetState(abi::kRuntimeStateStopped);
            return error;
        }
        return ERROR_SUCCESS;
    }

    void RequestStop() noexcept {
        std::shared_ptr<ServiceGraph> active_services;
        {
            std::scoped_lock lock(state_mutex_);
            stop_requested_.store(true);
            const abi::RuntimeState state = state_.load();
            if (state != abi::kRuntimeStateStoppingServices &&
                state != abi::kRuntimeStateStopped) {
                active_services = options_.services;
            }
            if (state != abi::kRuntimeStateFailed &&
                state != abi::kRuntimeStateStoppingPlugins &&
                state != abi::kRuntimeStateStoppingServices &&
                state != abi::kRuntimeStateStopped) {
                state_.store(abi::kRuntimeStateStopRequested);
            }
        }
        if (active_services) active_services->CancelStartup();
        lifecycle_stop_source_.request_stop();
        // Close caller-owned work immediately, but keep domain workers alive
        // until ServiceGraph stop callbacks have completed.
        dispatchers_.CloseExternalPosts();
        state_condition_.notify_all();
    }

    bool WaitForStop(std::chrono::milliseconds timeout) const noexcept {
        if (state_.load() == abi::kRuntimeStateStopped) return true;
        std::unique_lock lock(state_mutex_);
        const auto stopped = [this] {
            return state_.load() == abi::kRuntimeStateStopped;
        };
        if (timeout == (std::chrono::milliseconds::max)()) {
            state_condition_.wait(lock, stopped);
            return true;
        }
        return state_condition_.wait_for(lock, timeout, stopped);
    }

    void Join() noexcept {
        std::scoped_lock lock(join_mutex_);
        JoinThread(lifecycle_thread_);
    }

    RuntimeSessionSnapshot Snapshot() const noexcept {
        return RuntimeSessionSnapshot{state_.load(), last_error_.load(), generation_};
    }

    const RuntimeStartContext& StartContext() const noexcept {
        return start_context_;
    }

    RuntimeDispatchers& Dispatchers() noexcept {
        return dispatchers_;
    }

    const RuntimeDispatchers& Dispatchers() const noexcept {
        return dispatchers_;
    }

private:
    void JoinThread(std::jthread& thread) noexcept {
        if (!thread.joinable() || thread.get_id() == std::this_thread::get_id()) return;
        try {
            thread.join();
        } catch (...) {
            DWORD expected = ERROR_SUCCESS;
            const DWORD error = ExceptionError();
            static_cast<void>(last_error_.compare_exchange_strong(expected, error));
            try {
                thread.detach();
            } catch (...) {
            }
        }
    }

    void SetState(abi::RuntimeState state) noexcept {
        {
            std::scoped_lock lock(state_mutex_);
            state_.store(state);
        }
        state_condition_.notify_all();
        if (state == abi::kRuntimeStateStopped) NotifyStopped();
    }

    void NotifyStopped() noexcept {
        if (on_stopped_notified_.exchange(true, std::memory_order_acq_rel)) return;
        auto callback = std::move(options_.on_stopped);
        if (!callback) return;
        try {
            callback(Snapshot());
        } catch (...) {
        }
    }

    bool SetStartingState(abi::RuntimeState state) noexcept {
        {
            std::scoped_lock lock(state_mutex_);
            if (stop_requested_.load()) return false;
            state_.store(state);
        }
        state_condition_.notify_all();
        return true;
    }

    void ReportFailure(DWORD error) noexcept {
        if (error == ERROR_SUCCESS) error = ERROR_GEN_FAILURE;
        DWORD expected = ERROR_SUCCESS;
        static_cast<void>(last_error_.compare_exchange_strong(expected, error));
        std::shared_ptr<ServiceGraph> active_services;
        {
            std::scoped_lock lock(state_mutex_);
            stop_requested_.store(true);
            const abi::RuntimeState state = state_.load();
            if (state != abi::kRuntimeStateStoppingServices &&
                state != abi::kRuntimeStateStopped) {
                active_services = options_.services;
            }
            if (state != abi::kRuntimeStateStoppingPlugins &&
                state != abi::kRuntimeStateStoppingServices &&
                state != abi::kRuntimeStateStopped) {
                state_.store(abi::kRuntimeStateFailed);
            }
        }
        if (active_services) active_services->CancelStartup();
        lifecycle_stop_source_.request_stop();
        dispatchers_.CloseExternalPosts();
        state_condition_.notify_all();
    }

    void LaunchWorkers() noexcept {
        try {
            active_workers_.reserve(options_.workers.size());
        } catch (...) {
            ReportFailure(ExceptionError());
            return;
        }
        for (std::size_t index = 0; index < options_.workers.size(); ++index) {
            if (stop_requested_.load()) break;
            active_worker_count_.fetch_add(1, std::memory_order_relaxed);
            try {
                active_workers_.emplace_back([this, index](std::stop_token stop_token) {
                    DWORD result = ERROR_SUCCESS;
                    try {
                        const auto& worker = options_.workers[index];
                        if (!worker.run) {
                            result = ERROR_INVALID_FUNCTION;
                        } else {
                            result = worker.run(stop_token);
                        }
                    } catch (...) {
                        result = ExceptionError();
                    }
                    if (result != ERROR_SUCCESS) {
                        if (!stop_token.stop_requested() && !stop_requested_.load()) {
                            ReportFailure(result);
                        } else if (result != ERROR_CANCELLED && result != ERROR_OPERATION_ABORTED) {
                            DWORD expected = ERROR_SUCCESS;
                            static_cast<void>(last_error_.compare_exchange_strong(expected, result));
                        }
                    }
                    WorkerFinished();
                });
            } catch (...) {
                active_worker_count_.fetch_sub(1, std::memory_order_release);
                ReportFailure(ExceptionError());
                break;
            }
        }
    }

    void MonitorExternalStop(std::stop_token stop_token) noexcept {
        HANDLE cancel_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (cancel_event == nullptr) {
            while (!stop_token.stop_requested() && !stop_requested_.load()) {
                const DWORD result = WaitForSingleObject(external_stop_event_, 25);
                if (result == WAIT_OBJECT_0) {
                    RequestStop();
                    return;
                }
                if (result == WAIT_FAILED) {
                    ReportFailure(GetLastError());
                    return;
                }
            }
            return;
        }
        {
            std::stop_callback on_stop(stop_token, [cancel_event] {
                static_cast<void>(SetEvent(cancel_event));
            });
            if (!stop_token.stop_requested() && !stop_requested_.load()) {
                const HANDLE handles[]{external_stop_event_, cancel_event};
                const DWORD result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                if (result == WAIT_OBJECT_0) RequestStop();
                else if (result == WAIT_FAILED) ReportFailure(GetLastError());
            }
        }
        CloseHandle(cancel_event);
    }

    void StopExternalMonitor() noexcept {
        external_stop_thread_.request_stop();
        JoinThread(external_stop_thread_);
    }

    void StartServiceAsyncMonitor() noexcept {
        if (!options_.services) return;
        const std::shared_ptr<ServiceGraph> services = options_.services;
        try {
            service_async_monitor_thread_ = std::jthread(
                [this, services](std::stop_token thread_stop_token) {
                    const DWORD result = services->WaitForAsync(thread_stop_token);
                    if (result == ERROR_SUCCESS ||
                        thread_stop_token.stop_requested() ||
                        stop_requested_.load()) {
                        return;
                    }
                    if (result == ERROR_CANCELLED) {
                        RequestStop();
                    } else {
                        ReportFailure(result);
                    }
                });
        } catch (...) {
            if (!stop_requested_.load()) ReportFailure(ExceptionError());
        }
    }

    void WorkerFinished() noexcept {
        if (active_worker_count_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            workers_finished_.request_stop();
        }
    }

    std::chrono::milliseconds ShutdownWait(std::chrono::steady_clock::time_point started) noexcept {
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);
        if (waited < options_.plugin_stop_timeout) return options_.plugin_stop_timeout - waited;
        DWORD expected = ERROR_SUCCESS;
        static_cast<void>(last_error_.compare_exchange_strong(expected, ERROR_TIMEOUT));
        // Report the deadline once, but never release a callback's owner early.
        return std::chrono::milliseconds::max();
    }

    void PumpUntilFinished(std::stop_token finished, std::chrono::steady_clock::time_point started) noexcept {
        while (!finished.stop_requested()) {
            static_cast<void>(dispatchers_.PumpLifecycle());
            if (finished.stop_requested()) break;
            dispatchers_.WaitForLifecycleWork(finished, ShutdownWait(started));
        }
    }

    void StopWorkers() noexcept {
        for (auto worker = active_workers_.rbegin(); worker != active_workers_.rend(); ++worker) {
            worker->request_stop();
        }
        // Release the launcher's reference only after all workers have been
        // started. An early worker may finish before the next one is launched.
        WorkerFinished();
        PumpUntilFinished(workers_finished_.get_token(), std::chrono::steady_clock::now());
        for (auto worker = active_workers_.rbegin(); worker != active_workers_.rend(); ++worker) {
            JoinThread(*worker);
        }
        active_workers_.clear();
    }

    void DrainCallbackLifetimes() noexcept {
        using Ms = std::chrono::milliseconds;
        const auto started = std::chrono::steady_clock::now();
        if (dispatchers_.DrainExternalWork(Ms::zero()) && dispatchers_.DrainInvocations(Ms::zero())) return;

        // A running callback can still make synchronous requests to Lifecycle.
        // Only the blocking waits move off the owner thread, never the callbacks.
        try {
            std::stop_source drained;
            std::thread waiter([&] {
                static_cast<void>(dispatchers_.DrainExternalWork(Ms::max()));
                static_cast<void>(dispatchers_.DrainInvocations(Ms::max()));
                drained.request_stop();
            });
            PumpUntilFinished(drained.get_token(), started);
            waiter.join();
        } catch (...) {
            // Thread creation can fail under memory pressure. Keep draining on
            // the owner and give queued requests a turn between bounded waits.
            while (!dispatchers_.DrainExternalWork(Ms(10)) || !dispatchers_.DrainInvocations(Ms(10))) {
                static_cast<void>(ShutdownWait(started));
                static_cast<void>(dispatchers_.PumpLifecycle());
            }
        }
        static_cast<void>(ShutdownWait(started));
    }

    void Lifecycle(std::stop_token lifecycle_stop_token) noexcept {
        dispatchers_.BindLifecycleToCurrentThread();
        const detail::ServiceWaitPump service_pump{[this](std::stop_token done) {
            if (done.stop_possible()) {
                dispatchers_.WaitForLifecycleWork(done, std::chrono::milliseconds::max());
            }
            if (!done.stop_requested()) static_cast<void>(dispatchers_.PumpLifecycle());
        }};
        bool initialization_started{};
        if (!dispatchers_.StartWorkers() && !stop_requested_.load()) {
            ReportFailure(ERROR_GEN_FAILURE);
        }
        if (SetStartingState(abi::kRuntimeStateStartingBlockingServices)) {
            DWORD result = ERROR_SUCCESS;
            initialization_started = true;
            try {
                if (options_.initialize) result = options_.initialize(lifecycle_stop_token);
                if (result == ERROR_SUCCESS && options_.services) {
                    result = options_.services->Build();
                }
                if (result == ERROR_SUCCESS && options_.services) {
                    result = options_.services->StartAllWithPump(lifecycle_stop_token, std::cref(service_pump));
                }
            } catch (...) {
                result = ExceptionError();
            }
            if (result != ERROR_SUCCESS && !stop_requested_.load()) {
                ReportFailure(result);
            }
        }

        if (SetStartingState(abi::kRuntimeStateStartingAsyncServices)) {
            LaunchWorkers();
        }
        if (SetStartingState(abi::kRuntimeStateAwaitingGameReadiness)) {
            if (SetStartingState(abi::kRuntimeStateRunning)) {
                StartServiceAsyncMonitor();
                if (!stop_requested_.load()) {
                    dispatchers_.RunLifecycle(lifecycle_stop_token);
                }
                if (!stop_requested_.load()) RequestStop();
            }
        }

        SetState(abi::kRuntimeStateStoppingPlugins);
        StopWorkers();
        service_async_monitor_thread_.request_stop();
        // Cancel stale affinity requests while preserving admission for startup
        // completion and service stop callbacks, which still need Lifecycle.
        dispatchers_.CancelQueuedInvocations();
        DrainCallbackLifetimes();
        if (options_.stop_plugins) {
            try {
                const DWORD result = options_.stop_plugins(options_.plugin_stop_timeout);
                if (result != ERROR_SUCCESS) {
                    DWORD expected = ERROR_SUCCESS;
                    static_cast<void>(last_error_.compare_exchange_strong(expected, result));
                }
            } catch (...) {
                DWORD expected = ERROR_SUCCESS;
                const DWORD error = ExceptionError();
                static_cast<void>(last_error_.compare_exchange_strong(expected, error));
            }
        }
        SetState(abi::kRuntimeStateStoppingServices);
        if (options_.services) {
            const DWORD result = options_.services->StopAllWithPump(std::cref(service_pump));
            if (result != ERROR_SUCCESS) {
                DWORD expected = ERROR_SUCCESS;
                static_cast<void>(last_error_.compare_exchange_strong(expected, result));
            }
        }
        JoinThread(service_async_monitor_thread_);
        dispatchers_.RequestStop();
        dispatchers_.JoinWorkers();
        if (initialization_started && options_.shutdown) {
            try {
                options_.shutdown();
            } catch (...) {
                DWORD expected = ERROR_SUCCESS;
                const DWORD error = ExceptionError();
                static_cast<void>(last_error_.compare_exchange_strong(expected, error));
            }
        }
        options_.workers.clear();
        options_.services.reset();
        options_.initialize = {};
        options_.stop_plugins = {};
        options_.shutdown = {};
        StopExternalMonitor();
        SetState(abi::kRuntimeStateStopped);
    }

    RuntimeStartContext start_context_;
    RuntimeSessionOptions options_;
    RuntimeDispatchers dispatchers_;
    const std::uint64_t generation_;
    HANDLE external_stop_event_{};
    DWORD initialization_error_{ERROR_SUCCESS};

    std::atomic<abi::RuntimeState> state_{abi::kRuntimeStateDormant};
    std::atomic<DWORD> last_error_{ERROR_SUCCESS};
    std::atomic_bool stop_requested_{};
    std::atomic_bool on_stopped_notified_{};
    std::stop_source lifecycle_stop_source_;
    std::jthread lifecycle_thread_;
    std::jthread external_stop_thread_;
    std::jthread service_async_monitor_thread_;
    std::vector<std::jthread> active_workers_;
    std::atomic_size_t active_worker_count_{1};
    std::stop_source workers_finished_;

    std::mutex start_mutex_;
    std::mutex join_mutex_;
    mutable std::mutex state_mutex_;
    mutable std::condition_variable state_condition_;
};

RuntimeSession::RuntimeSession(RuntimeStartContext start_context, RuntimeSessionOptions options)
    : impl_(std::make_unique<Impl>(std::move(start_context), std::move(options))) {}

RuntimeSession::~RuntimeSession() = default;

DWORD RuntimeSession::Start() noexcept {
    return impl_->Start();
}

void RuntimeSession::RequestStop() noexcept {
    impl_->RequestStop();
}

bool RuntimeSession::WaitForStop(std::chrono::milliseconds timeout) const noexcept {
    return impl_->WaitForStop(timeout);
}

void RuntimeSession::Join() noexcept {
    impl_->Join();
}

RuntimeSessionSnapshot RuntimeSession::Snapshot() const noexcept {
    return impl_->Snapshot();
}

const RuntimeStartContext& RuntimeSession::StartContext() const noexcept {
    return impl_->StartContext();
}

RuntimeDispatchers& RuntimeSession::Dispatchers() noexcept {
    return impl_->Dispatchers();
}

const RuntimeDispatchers& RuntimeSession::Dispatchers() const noexcept {
    return std::as_const(*impl_).Dispatchers();
}

ABC_NAMESPACE_END
