#include <abc/brand_config.hpp>
#include "abc/dispatcher.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>

ABC_NAMESPACE_BEGIN

const char* TaskStateName(TaskState state) noexcept {
    switch (state) {
        case TaskState::Queued: return "queued";
        case TaskState::Running: return "running";
        case TaskState::Completed: return "completed";
        case TaskState::Cancelled: return "cancelled";
        case TaskState::Failed: return "failed";
    }
    return "unknown";
}

namespace {

const std::string kInvocationOwner = ABC_SERVICE_ID("service-affinity");

struct Task {
    TaskHandle handle;
    // A service invocation has no external owner. Even an empty external
    // name is a distinct key for cancellation, generation changes and drains.
    std::optional<std::string> owner;
    std::uint64_t generation{};
    TaskState state{TaskState::Queued};
    Dispatcher::Callback callback;
    std::exception_ptr failure;
    std::string failure_message;
    // A cancelled task stays alive while its capture is released outside the
    // queue lock. Link the existing tasks, since shutdown cannot require an
    // allocation for a temporary queue or callback array.
    std::shared_ptr<Task> next_cancelled;
};

using TaskPtr = std::shared_ptr<Task>;
struct GenerationActivity {
    std::uint64_t generation{};
    std::size_t count{};
};

// Drain receives a borrowed name. Look it up without allocating a string or
// scanning the generations of unrelated plugins. A null owner is internal work.
struct OwnerHash : std::hash<std::optional<std::string_view>> {
    using is_transparent = void;
};

struct OwnerActivity {
    std::optional<std::uint64_t> current;
    // Both queued and running captures keep their generation alive until
    // destruction finishes. Usually only one generation is active.
    std::vector<GenerationActivity> active;
};

std::string CurrentExceptionMessage() noexcept {
    try {
        throw;
    } catch (const std::exception& error) {
        try {
            return error.what();
        } catch (...) {
            return {};
        }
    } catch (...) {
        try {
            return "non-standard exception";
        } catch (...) {
            return {};
        }
    }
}

struct Cancellations {
    TaskPtr first;
    TaskPtr* tail{&first};
    std::size_t count{};

    void Take(const TaskPtr& task) noexcept {
        task->state = TaskState::Cancelled;
        *tail = task;
        tail = &task->next_cancelled;
        ++count;
    }
};

}  // namespace

class Dispatcher::Impl final {
public:
    explicit Impl(DispatcherOptions options)
        : terminal_history_capacity_(options.terminal_history_capacity) {}

    TaskHandle Post(std::optional<std::string> owner, std::uint64_t generation, Callback callback) {
        auto task = std::make_shared<Task>();
        task->owner = std::move(owner);
        task->generation = generation;
        task->callback = std::move(callback);

        bool stale{};
        {
            std::scoped_lock lock(mutex_);
            task->handle = NextHandleLocked();

            auto [owner_slot, inserted] = owners_.try_emplace(task->owner);
            auto& activity = owner_slot->second;
            stale = activity.current && *activity.current != generation;
            task->state = stale ? TaskState::Cancelled : TaskState::Queued;
            try {
                tasks_.emplace(task->handle.value, task);
                auto member = std::ranges::find(
                    activity.active, generation, &GenerationActivity::generation);
                if (member == activity.active.end()) {
                    activity.active.push_back({generation});
                    member = std::prev(activity.active.end());
                }
                if (!stale) {
                    queue_.push_back(task);
                    queued_count_.fetch_add(1, std::memory_order_release);
                }
                ++member->count;
                ++outstanding_;
                ++pending_;
            } catch (...) {
                tasks_.erase(task->handle.value);
                if (inserted) owners_.erase(owner_slot);
                else if (!activity.active.empty() && activity.active.back().count == 0)
                    activity.active.pop_back();
                throw;
            }
        }

        // Drain waiters share this condition with the owner thread. Waking only
        // a drain waiter can leave a queued invocation without a running pump.
        condition_.notify_all();

        if (stale) {
            Callback discarded = std::move(task->callback);
            discarded = {};
            FinishCancellation(task);
            condition_.notify_all();
        }
        return task->handle;
    }

    bool Cancel(TaskHandle handle) {
        Callback discarded;
        TaskPtr task;
        {
            std::scoped_lock lock(mutex_);
            const auto found = tasks_.find(handle.value);
            if (found == tasks_.end() || found->second->state != TaskState::Queued) return false;
            task = found->second;
            task->state = TaskState::Cancelled;
            discarded = std::move(task->callback);
            const auto remaining = queued_count_.fetch_sub(1, std::memory_order_release) - 1;
            // A paused render thread may not pump for the lifetime of a
            // plugin. Release cancelled entries without repeatedly moving a
            // large live queue when handles are cancelled one at a time.
            while (!queue_.empty() && queue_.front()->state == TaskState::Cancelled)
                queue_.pop_front();
            while (!queue_.empty() && queue_.back()->state == TaskState::Cancelled)
                queue_.pop_back();
            if (queue_.size() - remaining > remaining) {
                std::erase_if(queue_, [](const TaskPtr& entry) {
                    return entry->state == TaskState::Cancelled;
                });
            }
        }

        discarded = {};
        FinishCancellation(task);
        condition_.notify_all();
        return true;
    }

    std::size_t CancelPending() noexcept {
        Cancellations cancelled;
        {
            std::scoped_lock lock(mutex_);
            for (const auto& task : queue_) {
                if (task->state == TaskState::Queued) cancelled.Take(task);
            }
            queue_.clear();
            queued_count_.store(0, std::memory_order_release);
        }
        FinishCancellation(cancelled);
        return cancelled.count;
    }

    std::size_t CancelPendingExcept(
        std::optional<std::string_view> retained_owner, std::uint64_t retained_generation) noexcept {
        Cancellations cancelled;
        {
            std::scoped_lock lock(mutex_);
            CancelMatchingLocked(cancelled, [&](const Task& task) {
                return task.owner != retained_owner || task.generation != retained_generation;
            });
        }
        FinishCancellation(cancelled);
        return cancelled.count;
    }

    bool DrainAll(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        const auto idle = [this] { return outstanding_ == 0; };
        if (timeout == std::chrono::milliseconds::max()) {
            condition_.wait(lock, idle);
            return true;
        }
        return condition_.wait_for(
            lock, (std::max)(timeout, std::chrono::milliseconds::zero()), idle);
    }

    std::size_t CancelOwnerGeneration(
        std::optional<std::string_view> owner, std::uint64_t generation) noexcept {
        Cancellations cancelled;
        {
            std::scoped_lock lock(mutex_);
            CancelMatchingLocked(cancelled, [&](const Task& task) {
                return task.owner == owner && task.generation == generation;
            });
        }
        FinishCancellation(cancelled);
        return cancelled.count;
    }

    void SetGeneration(std::optional<std::string> owner, std::uint64_t generation) {
        Cancellations cancelled;
        {
            std::scoped_lock lock(mutex_);
            owners_[owner].current = generation;
            CancelMatchingLocked(cancelled, [&](const Task& task) {
                return task.owner == owner && task.generation != generation;
            });
        }
        FinishCancellation(cancelled);
    }

    bool Drain(
        std::string_view owner,
        std::uint64_t generation,
        std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        const auto drained = [&] {
            if (outstanding_ == 0) return true;
            // Compare only active owners for short queues. Fall back to the generation
            // table if any capture is running, being destroyed or waiting behind a cancelled entry.
            if (outstanding_ <= 4 && queue_.size() == outstanding_ &&
                queued_count_.load(std::memory_order_relaxed) == outstanding_) {
                for (const auto& task : queue_) {
                    if (task->generation == generation && task->owner == owner) return false;
                }
                return true;
            }
            const auto found = owners_.find(owner);
            return found == owners_.end() || std::ranges::none_of(
                found->second.active, [generation](const auto& entry) {
                    return entry.generation == generation;
                });
        };
        if (timeout == std::chrono::milliseconds::max()) {
            condition_.wait(lock, drained);
            return true;
        }
        return condition_.wait_for(
            lock, (std::max)(timeout, std::chrono::milliseconds::zero()), drained);
    }

    void BindToCurrentThread() noexcept {
        const auto current = std::this_thread::get_id();
        const std::size_t current_hash = std::hash<std::thread::id>{}(current);
        if (bound_thread_set_.load(std::memory_order_acquire) &&
            bound_thread_hash_.load(std::memory_order_acquire) == current_hash) {
            return;
        }
        std::scoped_lock lock(mutex_);
        if (bound_thread_ == std::thread::id{}) {
            bound_thread_ = current;
            bound_thread_hash_.store(current_hash, std::memory_order_release);
            bound_thread_set_.store(true, std::memory_order_release);
        }
        assert(bound_thread_ == current && "Dispatcher used from the wrong thread");
    }

    bool IsCurrentThread() const noexcept {
        std::scoped_lock lock(mutex_);
        return bound_thread_ != std::thread::id{} &&
            bound_thread_ == std::this_thread::get_id();
    }

    std::thread::id BoundThread() const noexcept {
        std::scoped_lock lock(mutex_);
        return bound_thread_;
    }

    std::size_t Pump(std::size_t max_callbacks) noexcept {
        if (max_callbacks == 0) return 0;
        const auto current = std::this_thread::get_id();
        const std::size_t current_hash = std::hash<std::thread::id>{}(current);
        if (bound_thread_set_.load(std::memory_order_acquire) &&
            bound_thread_hash_.load(std::memory_order_acquire) == current_hash &&
            queued_count_.load(std::memory_order_acquire) == 0) {
            return 0;
        }
        BindToCurrentThread();
        {
            std::scoped_lock lock(mutex_);
            if (bound_thread_ != current) return 0;
        }

        std::size_t invoked{};
        while (invoked < max_callbacks) {
            TaskPtr task;
            Callback callback;
            bool stale{};
            {
                std::scoped_lock lock(mutex_);
                while (!queue_.empty() && queue_.front()->state != TaskState::Queued) {
                    queue_.pop_front();
                }
                if (queue_.empty()) {
                    queued_count_.store(0, std::memory_order_release);
                    break;
                }

                task = queue_.front();
                queue_.pop_front();
                queued_count_.fetch_sub(1, std::memory_order_release);
                const auto& current_generation = owners_.find(task->owner)->second.current;
                stale = current_generation && *current_generation != task->generation;
                if (stale) {
                    task->state = TaskState::Cancelled;
                } else {
                    task->state = TaskState::Running;
                    --pending_;
                }
                callback = std::move(task->callback);
            }

            if (stale) {
                callback = {};
                FinishCancellation(task);
                condition_.notify_all();
                continue;
            }

            std::exception_ptr failure;
            std::string failure_message;
            try {
                callback();
            } catch (...) {
                failure = std::current_exception();
                failure_message = CurrentExceptionMessage();
            }
            callback = {};

            TaskPtr expired;
            {
                std::scoped_lock lock(mutex_);
                task->failure = failure;
                task->failure_message = std::move(failure_message);
                task->state = failure ? TaskState::Failed : TaskState::Completed;
                FinishActivityLocked(*task);
                expired = RecordTerminalLocked(task);
            }
            condition_.notify_all();
            ++invoked;
        }
        return invoked;
    }

    void WaitForWork(std::stop_token stop, std::chrono::milliseconds timeout) noexcept {
        std::unique_lock lock(mutex_);
        const auto ready = [this] { return queued_count_.load(std::memory_order_relaxed) != 0; };
        if (timeout == std::chrono::milliseconds::max()) {
            static_cast<void>(condition_.wait(lock, stop, ready));
        } else {
            static_cast<void>(condition_.wait_for(lock, stop, timeout, ready));
        }
    }

    void Run(std::stop_token stop_token) noexcept {
        BindToCurrentThread();
        while (!stop_token.stop_requested()) {
            static_cast<void>(Pump((std::numeric_limits<std::size_t>::max)()));
            WaitForWork(stop_token, std::chrono::milliseconds::max());
        }
    }

    std::optional<TaskSnapshot> GetTask(TaskHandle handle) const {
        std::scoped_lock lock(mutex_);
        const auto found = tasks_.find(handle.value);
        if (found == tasks_.end()) return std::nullopt;
        const Task& task = *found->second;
        return TaskSnapshot{
            task.handle, task.owner ? *task.owner : kInvocationOwner,
            task.generation, task.state, task.failure_message};
    }

    std::optional<TaskState> GetState(TaskHandle handle) const {
        std::scoped_lock lock(mutex_);
        const auto found = tasks_.find(handle.value);
        if (found == tasks_.end()) return std::nullopt;
        return found->second->state;
    }

    std::vector<TaskFailure> Failures() const {
        std::vector<TaskFailure> failures;
        {
            std::scoped_lock lock(mutex_);
            for (const auto& [id, task] : tasks_) {
                static_cast<void>(id);
                if (task->state != TaskState::Failed) continue;
                failures.push_back(TaskFailure{
                    task->handle,
                    task->owner ? *task->owner : kInvocationOwner,
                    task->generation,
                    task->failure_message,
                    task->failure});
            }
        }
        std::ranges::sort(failures, {}, [](const TaskFailure& failure) {
            return failure.handle.value;
        });
        return failures;
    }

    std::size_t TrackedTaskCount() const noexcept {
        std::scoped_lock lock(mutex_);
        return tasks_.size();
    }

    std::size_t PendingCount() const noexcept {
        std::scoped_lock lock(mutex_);
        return pending_;
    }

private:
    TaskHandle NextHandleLocked() noexcept {
        TaskHandle result;
        do {
            result.value = next_handle_++;
        } while (result.value == 0 || tasks_.contains(result.value));
        return result;
    }

    template <class Predicate>
    void CancelMatchingLocked(Cancellations& cancelled, Predicate match) noexcept {
        std::erase_if(queue_, [&](const TaskPtr& task) {
            if (task->state == TaskState::Cancelled) return true;
            if (!match(*task)) return false;
            cancelled.Take(task);
            return true;
        });
        queued_count_.store(queue_.size(), std::memory_order_release);
    }

    void FinishActivityLocked(const Task& task) noexcept {
        auto owner = owners_.find(task.owner);
        auto& active = owner->second.active;
        const auto member = std::ranges::find(active, task.generation, &GenerationActivity::generation);
        if (--member->count == 0) active.erase(member);
        if (active.empty() && !owner->second.current) owners_.erase(owner);
        --outstanding_;
    }

    void FinishCancellation(const TaskPtr& task) noexcept {
        TaskPtr expired;
        std::scoped_lock lock(mutex_);
        --pending_;
        FinishActivityLocked(*task);
        expired = RecordTerminalLocked(task);
    }

    void FinishCancellation(Cancellations& cancelled) noexcept {
        if (!cancelled.first) return;
        // Unlink iteratively. Evicted exception payloads may re-enter this
        // dispatcher and must also be destroyed outside the queue lock.
        while (cancelled.first) {
            auto task = std::move(cancelled.first);
            cancelled.first = std::move(task->next_cancelled);
            task->callback = {};
            FinishCancellation(task);
        }
        condition_.notify_all();
    }

    // Each insertion can evict one task. Keep it alive until the caller
    // unlocks, since an exception payload can run user code on destruction.
    [[nodiscard]] TaskPtr RecordTerminalLocked(const TaskPtr& task) noexcept {
        try {
            terminal_history_.push_back(task->handle.value);
        } catch (...) {
            tasks_.erase(task->handle.value);
            return {};
        }
        if (terminal_history_.size() > terminal_history_capacity_) {
            const std::uint64_t expired = terminal_history_.front();
            terminal_history_.pop_front();
            const auto found = tasks_.find(expired);
            if (found != tasks_.end() &&
                found->second->state != TaskState::Queued &&
                found->second->state != TaskState::Running) {
                auto removed = std::move(found->second);
                tasks_.erase(found);
                return removed;
            }
        }
        return {};
    }

    mutable std::mutex mutex_;
    std::condition_variable_any condition_;
    std::deque<TaskPtr> queue_;
    std::deque<std::uint64_t> terminal_history_;
    std::unordered_map<std::uint64_t, TaskPtr> tasks_;
    std::unordered_map<std::optional<std::string>, OwnerActivity, OwnerHash, std::equal_to<>> owners_;
    std::size_t pending_{};
    std::size_t outstanding_{};
    std::thread::id bound_thread_;
    std::atomic_bool bound_thread_set_{};
    std::atomic_size_t bound_thread_hash_{};
    std::atomic_size_t queued_count_{};
    std::uint64_t next_handle_{1};
    const std::size_t terminal_history_capacity_;
};

Dispatcher::Dispatcher(DispatcherOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

Dispatcher::~Dispatcher() = default;

TaskHandle Dispatcher::Post(std::string owner, std::uint64_t generation, Callback callback) {
    return impl_->Post(std::move(owner), generation, std::move(callback));
}

TaskHandle Dispatcher::PostInvocation(Callback callback) {
    return impl_->Post(std::nullopt, 0, std::move(callback));
}

void Dispatcher::CancelExternalPosts() noexcept {
    impl_->CancelPendingExcept(std::nullopt, 0);
}

void Dispatcher::CancelInvocations() noexcept {
    impl_->CancelOwnerGeneration(std::nullopt, 0);
}

bool Dispatcher::Cancel(TaskHandle handle) {
    return impl_->Cancel(handle);
}

std::size_t Dispatcher::CancelPending() noexcept {
    return impl_->CancelPending();
}

std::size_t Dispatcher::CancelPendingExcept(
    std::string_view retained_owner, std::uint64_t retained_generation) {
    return impl_->CancelPendingExcept(retained_owner, retained_generation);
}

bool Dispatcher::DrainAll(std::chrono::milliseconds timeout) {
    return impl_->DrainAll(timeout);
}

std::size_t Dispatcher::CancelOwnerGeneration(
    std::string_view owner, std::uint64_t generation) {
    return impl_->CancelOwnerGeneration(owner, generation);
}

void Dispatcher::SetGeneration(std::string owner, std::uint64_t generation) {
    impl_->SetGeneration(std::move(owner), generation);
}

bool Dispatcher::Drain(
    std::string_view owner,
    std::uint64_t generation,
    std::chrono::milliseconds timeout) {
    return impl_->Drain(owner, generation, timeout);
}

void Dispatcher::BindToCurrentThread() noexcept {
    impl_->BindToCurrentThread();
}

bool Dispatcher::IsCurrentThread() const noexcept {
    return impl_->IsCurrentThread();
}

std::thread::id Dispatcher::BoundThread() const noexcept {
    return impl_->BoundThread();
}

std::size_t Dispatcher::Pump(std::size_t max_callbacks) noexcept {
    return impl_->Pump(max_callbacks);
}

void Dispatcher::WaitForWork(std::stop_token stop, std::chrono::milliseconds timeout) noexcept {
    impl_->WaitForWork(stop, timeout);
}

void Dispatcher::Run(std::stop_token stop_token) noexcept {
    impl_->Run(stop_token);
}

std::optional<TaskSnapshot> Dispatcher::GetTask(TaskHandle handle) const {
    return impl_->GetTask(handle);
}

std::optional<TaskState> Dispatcher::GetState(TaskHandle handle) const {
    return impl_->GetState(handle);
}

std::vector<TaskFailure> Dispatcher::Failures() const {
    return impl_->Failures();
}

std::size_t Dispatcher::TrackedTaskCount() const noexcept {
    return impl_->TrackedTaskCount();
}

std::size_t Dispatcher::PendingCount() const noexcept {
    return impl_->PendingCount();
}

ABC_NAMESPACE_END
