#include <abc/brand_config.hpp>
#include "abc/ipc_registry.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <new>
#include <queue>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace {

constexpr std::uint32_t kMaximumPayloadBytes = 4U * 1024U * 1024U;
constexpr std::uint32_t kMaximumQueueDepth = 4096U;
constexpr std::uint32_t kMaximumTimeoutMilliseconds = 30'000U;
constexpr std::size_t kMaximumMetricSamples = 1024U;

abi::StatusV1 Status(
    const std::uint32_t code,
    const abi::IpcErrorV1 detail = abi::kIPC_ERROR_V1_NONE,
    const char* message = nullptr) noexcept {
    return {code, static_cast<std::uint32_t>(detail),
            {message, message == nullptr ? 0U : std::strlen(message)}};
}

bool IsReverseDomainId(const std::string_view value) noexcept {
    if (value.empty() || value.size() > 192 || value.front() == '.' || value.back() == '.' ||
        value.find('\0') != std::string_view::npos) {
        return false;
    }
    std::size_t dots{};
    bool segment_start = true;
    for (const char character : value) {
        if (character == '.') {
            if (segment_start) return false;
            ++dots;
            segment_start = true;
            continue;
        }
        const bool valid = (character >= 'a' && character <= 'z') ||
            (character >= '0' && character <= '9') || character == '-';
        if (!valid || (segment_start && character == '-')) return false;
        segment_start = false;
    }
    return dots >= 2 && !segment_start;
}

bool HashEqual(
    const abi::IpcSchemaHashV1& left, const abi::IpcSchemaHashV1& right) noexcept {
    return std::memcmp(left.bytes, right.bytes, abi::kIPC_SCHEMA_HASH_V1_SIZE) == 0;
}

bool HashPresent(const abi::IpcSchemaHashV1& hash) noexcept {
    return std::ranges::any_of(hash.bytes, [](const std::uint8_t value) { return value != 0; });
}

std::string HashHex(const abi::IpcSchemaHashV1& hash) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result(abi::kIPC_SCHEMA_HASH_V1_SIZE * 2U, '0');
    for (std::size_t index = 0; index < abi::kIPC_SCHEMA_HASH_V1_SIZE; ++index) {
        result[index * 2U] = digits[hash.bytes[index] >> 4U];
        result[index * 2U + 1U] = digits[hash.bytes[index] & 0x0fU];
    }
    return result;
}

bool ValidSpan(const abi::ByteSpanV1 span, const std::size_t maximum) noexcept {
    return (span.data != nullptr || span.size == 0) && span.size <= maximum;
}

std::vector<std::uint8_t> CopySpan(const abi::ByteSpanV1 span) {
    return span.size == 0
        ? std::vector<std::uint8_t>{}
        : std::vector<std::uint8_t>(span.data, span.data + span.size);
}

bool SameOwner(const IpcPluginOwner& left, const IpcPluginOwner& right) noexcept {
    return left.scope != nullptr && right.scope != nullptr &&
        left.scope->Owner() == right.scope->Owner() &&
        left.scope->Generation() == right.scope->Generation();
}

bool Owns(
    const IpcPluginOwner& owner,
    const std::shared_ptr<PluginScope>& scope,
    const abi::GenerationHandleV1 handle,
    const std::uint64_t token) noexcept {
    return owner.scope != nullptr && scope != nullptr && handle.id == token &&
        handle.generation == owner.scope->Generation() &&
        owner.scope->Owner() == scope->Owner() &&
        owner.scope->Generation() == scope->Generation();
}

bool HasDependency(const IpcPluginOwner& consumer, const IpcPluginOwner& provider) noexcept {
    if (SameOwner(consumer, provider)) return true;
    return consumer.scope != nullptr && provider.scope != nullptr &&
        std::ranges::find(consumer.dependencies, provider.scope->Owner()) !=
            consumer.dependencies.end();
}

IpcCallingDomain DomainForAffinity(const std::uint32_t affinity) noexcept {
    switch (affinity) {
    case abi::kIPC_AFFINITY_V1_LIFECYCLE: return IpcCallingDomain::Lifecycle;
    case abi::kIPC_AFFINITY_V1_WORKER: return IpcCallingDomain::Worker;
    case abi::kIPC_AFFINITY_V1_GAME: return IpcCallingDomain::Game;
    case abi::kIPC_AFFINITY_V1_RENDER: return IpcCallingDomain::Render;
    default: return IpcCallingDomain::Unknown;
    }
}

}  // namespace

class IpcRegistry::Impl final : public std::enable_shared_from_this<IpcRegistry::Impl> {
public:
    struct Endpoint final {
        IpcPluginOwner owner;
        std::uint64_t token{};
        std::string id;
        std::uint32_t major{};
        std::uint32_t minor{};
        abi::IpcSchemaHashV1 request_schema{};
        abi::IpcSchemaHashV1 response_schema{};
        abi::IpcSchemaHashV1 event_schema{};
        std::uint32_t modes{};
        std::uint32_t affinity{};
        std::uint32_t timeout_milliseconds{};
        std::uint32_t reentrancy{};
        std::uint32_t maximum_request_bytes{};
        std::uint32_t maximum_response_bytes{};
        std::uint32_t maximum_event_bytes{};
        std::uint32_t maximum_queue_depth{};
        abi::IpcRequestHandlerV1 handler{};
        void* callback_user{};
        std::atomic_bool active{true};
        std::atomic_size_t queued{};
        std::uint64_t calls{};
        std::uint64_t failures{};
        std::uint64_t timeouts{};
        std::uint64_t events{};
        std::deque<double> durations;
        std::unordered_set<std::string> consumers;
    };

    struct QueueReservation final {
        explicit QueueReservation(std::shared_ptr<Endpoint> value)
            : endpoint(std::move(value)) {}
        ~QueueReservation() { Release(); }
        void Release() noexcept {
            if (!endpoint) return;
            endpoint->queued.fetch_sub(1, std::memory_order_acq_rel);
            endpoint.reset();
        }

        std::shared_ptr<Endpoint> endpoint;
    };

    struct Pending final {
        IpcPluginOwner owner;
        std::shared_ptr<Endpoint> endpoint;
        std::uint64_t token{};
        std::uint64_t request_id{};
        abi::IpcCompletionCallbackV1 completion{};
        void* completion_user{};
        std::atomic_bool active{true};
        std::atomic_bool completion_claimed{false};
    };

    struct TimeoutEntry final {
        std::chrono::steady_clock::time_point deadline;
        std::weak_ptr<Pending> pending;
        std::uint64_t request_id{};
    };

    struct EarlierTimeout final {
        bool operator()(const TimeoutEntry& left, const TimeoutEntry& right) const noexcept {
            return left.deadline > right.deadline;
        }
    };

    struct Subscription final {
        IpcPluginOwner owner;
        std::shared_ptr<Endpoint> endpoint;
        std::uint64_t token{};
        abi::IpcEventCallbackV1 callback{};
        void* callback_user{};
        std::atomic_bool active{true};
    };

    explicit Impl(IpcPost external_post)
        : external_post_(std::move(external_post)),
          worker_([this](const std::stop_token stop) { RunWorker(stop); }),
          timeout_worker_([this](const std::stop_token stop) { RunTimeouts(stop); }) {}

    void Stop() noexcept {
        {
            std::scoped_lock lock(queue_mutex_, timeout_mutex_);
            worker_.request_stop();
            timeout_worker_.request_stop();
        }
        queue_condition_.notify_all();
        timeout_condition_.notify_all();
        if (worker_.joinable()) worker_.join();
        if (timeout_worker_.joinable()) timeout_worker_.join();
    }

    bool IsWorkerThread() const noexcept { return worker_.get_id() == std::this_thread::get_id(); }

    bool Post(
        const std::uint32_t affinity,
        const std::string& owner,
        const std::uint64_t generation,
        std::function<void()> callback) noexcept {
        try {
            if (affinity != abi::kIPC_AFFINITY_V1_CALLER &&
                affinity != abi::kIPC_AFFINITY_V1_WORKER) {
                return external_post_ && external_post_(affinity, owner, generation, std::move(callback));
            }
            {
                std::scoped_lock lock(queue_mutex_);
                if (worker_.get_stop_token().stop_requested()) return false;
                queue_.push(std::move(callback));
            }
            queue_condition_.notify_one();
            return true;
        } catch (...) {
            return false;
        }
    }

    void RemoveEndpoint(const std::shared_ptr<Endpoint>& endpoint) noexcept {
        if (!endpoint || !endpoint->active.exchange(false, std::memory_order_acq_rel)) return;
        std::unique_lock lock(mutex_);
        const auto found = endpoints_.find(endpoint->id);
        if (found != endpoints_.end() && found->second == endpoint) endpoints_.erase(found);

        // Detach in bounded batches: shutdown must not allocate to revoke resources.
        // Release runs the scope revokers, so it must stay outside the registry lock.
        const auto detach = [&](auto& entries) {
            std::array<std::pair<std::shared_ptr<PluginScope>, std::uint64_t>, 64> batch;
            for (;;) {
                std::size_t count = 0;
                for (auto it = entries.begin(); it != entries.end() && count < batch.size();) {
                    auto& state = it->second;
                    if (state->endpoint != endpoint) {
                        ++it;
                        continue;
                    }
                    state->active.store(false, std::memory_order_release);
                    batch[count++] = {state->owner.scope, it->first};
                    it = entries.erase(it);
                }
                if (!count) break;
                lock.unlock();
                for (std::size_t i = 0; i < count; ++i) {
                    static_cast<void>(batch[i].first->Release(batch[i].second));
                    batch[i].first.reset();
                }
                lock.lock();
                if (count < batch.size()) break;
            }
        };
        detach(subscriptions_);
        detach(pending_);
    }

    // Resolution precedes scope registration. Removal can finish between the two.
    template<class Table, class State>
    bool Attach(Table& entries, const std::shared_ptr<State>& state, std::uint64_t token) {
        std::scoped_lock lock(mutex_);
        if (!state->endpoint->active.load(std::memory_order_acquire) ||
            !state->active.load(std::memory_order_acquire)) return false;
        // Revocation reads the token under this same lock.
        state->token = token;
        return entries.emplace(token, state).second;
    }

    void RemovePending(const std::shared_ptr<Pending>& pending) noexcept {
        if (!pending || !pending->active.exchange(false, std::memory_order_acq_rel)) return;
        std::scoped_lock lock(mutex_);
        pending_.erase(pending->token);
    }

    void RemoveSubscription(const std::shared_ptr<Subscription>& subscription) noexcept {
        if (!subscription ||
            !subscription->active.exchange(false, std::memory_order_acq_rel)) return;
        std::scoped_lock lock(mutex_);
        subscriptions_.erase(subscription->token);
    }

    std::shared_ptr<QueueReservation> ReserveQueue(
        const std::shared_ptr<Endpoint>& endpoint) noexcept {
        if (!endpoint || endpoint->queued.fetch_add(1, std::memory_order_acq_rel) >=
                endpoint->maximum_queue_depth) {
            if (endpoint) endpoint->queued.fetch_sub(1, std::memory_order_acq_rel);
            return {};
        }
        try {
            return std::make_shared<QueueReservation>(endpoint);
        } catch (...) {
            endpoint->queued.fetch_sub(1, std::memory_order_acq_rel);
            return {};
        }
    }

    void CompletePending(const std::shared_ptr<Pending>& pending,
                         const abi::StatusV1 status, const abi::ByteSpanV1 response,
                         const bool timed_out = false) noexcept {
        if (!pending->active.load(std::memory_order_acquire) ||
            pending->completion_claimed.exchange(true, std::memory_order_acq_rel)) return;
        if (timed_out) {
            std::scoped_lock lock(mutex_);
            ++pending->endpoint->timeouts;
        }
        auto lease = pending->owner.scope->AcquireCallback(pending->owner.scope->Generation());
        if (lease && pending->active.load(std::memory_order_acquire)) {
            try {
                pending->completion(pending->completion_user,
                    {pending->token, pending->owner.scope->Generation()}, status, response);
            } catch (...) {}
        }
        static_cast<void>(pending->owner.scope->Release(pending->token));
    }

    void ScheduleTimeout(
        const std::shared_ptr<Pending>& pending,
        const std::uint32_t timeout_milliseconds) noexcept {
        try {
            {
                std::scoped_lock lock(timeout_mutex_);
                timeouts_.push({
                    std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_milliseconds),
                    pending,
                    pending->request_id});
            }
            timeout_condition_.notify_one();
        } catch (...) {
            // The dispatcher already accepted the request. Complete it exactly once
            // even if the timeout queue cannot grow and the task never runs.
            CompletePending(pending, Status(abi::kSTATUS_V1_FAILED, abi::kIPC_ERROR_V1_NONE,
                "IPC timeout scheduling failed"), {});
        }
    }

    std::shared_ptr<Endpoint> Resolve(
        const IpcPluginOwner& consumer,
        const abi::IpcEndpointSelectorV1* selector,
        const std::uint32_t mode,
        abi::StatusV1& status) const noexcept try {
        if (consumer.scope == nullptr || selector == nullptr ||
            selector->struct_size < sizeof(*selector) || selector->endpoint_id.data == nullptr) {
            status = Status(abi::kSTATUS_V1_INVALID_ARGUMENT);
            return {};
        }
        const std::string_view id(selector->endpoint_id.data, selector->endpoint_id.size);
        std::shared_ptr<Endpoint> endpoint;
        {
            std::scoped_lock lock(mutex_);
            const auto found = endpoints_.find(std::string(id));
            if (found != endpoints_.end()) endpoint = found->second;
        }
        if (!endpoint || !endpoint->active.load(std::memory_order_acquire)) {
            status = Status(abi::kSTATUS_V1_NOT_FOUND,
                abi::kIPC_ERROR_V1_PROVIDER_MISSING, "IPC provider is missing");
            return {};
        }
        if (!HasDependency(consumer, endpoint->owner)) {
            status = Status(abi::kSTATUS_V1_PERMISSION_DENIED,
                abi::kIPC_ERROR_V1_DEPENDENCY_REQUIRED,
                "IPC provider is not a declared dependency");
            return {};
        }
        if (selector->major_version != endpoint->major ||
            selector->minimum_minor_version > endpoint->minor) {
            status = Status(abi::kSTATUS_V1_CONFLICT,
                abi::kIPC_ERROR_V1_VERSION_MISMATCH, "IPC endpoint version mismatch");
            return {};
        }
        const bool schema_matches = mode == abi::kIPC_MODE_V1_EVENT
            ? HashEqual(selector->event_schema, endpoint->event_schema)
            : HashEqual(selector->request_schema, endpoint->request_schema) &&
                HashEqual(selector->response_schema, endpoint->response_schema);
        if (!schema_matches) {
            status = Status(abi::kSTATUS_V1_CONFLICT,
                abi::kIPC_ERROR_V1_SCHEMA_MISMATCH, "IPC endpoint schema mismatch");
            return {};
        }
        if ((endpoint->modes & mode) == 0) {
            status = Status(abi::kSTATUS_V1_UNAVAILABLE,
                abi::kIPC_ERROR_V1_MODE_UNAVAILABLE, "IPC call mode is unavailable");
            return {};
        }
        {
            std::scoped_lock lock(mutex_);
            endpoint->consumers.insert(consumer.scope->Owner());
        }
        status = Status(abi::kSTATUS_V1_OK);
        return endpoint;
    } catch (...) {
        status = Status(abi::kSTATUS_V1_FAILED);
        return {};
    }

    abi::StatusV1 RunRequest(
        const IpcPluginOwner& caller,
        const std::shared_ptr<Endpoint>& endpoint,
        const std::uint64_t request_id,
        const abi::ByteSpanV1 request,
        const abi::MutableByteSpanV1 response,
        std::size_t* response_size) noexcept {
        if (!endpoint || !endpoint->handler) {
            *response_size = 0;
            return Status(abi::kSTATUS_V1_UNAVAILABLE,
                abi::kIPC_ERROR_V1_MODE_UNAVAILABLE, "IPC request handler is unavailable");
        }
        auto lease = endpoint->owner.scope->AcquireCallback(endpoint->owner.scope->Generation());
        if (!lease || !endpoint->active.load(std::memory_order_acquire)) {
            *response_size = 0;
            return Status(abi::kSTATUS_V1_CANCELLED,
                abi::kIPC_ERROR_V1_STALE_GENERATION, "IPC provider generation is stale");
        }
        const std::string& caller_id = caller.scope->Owner();
        const abi::IpcRequestContextV1 context{
            sizeof(abi::IpcRequestContextV1), 0, request_id,
            {caller_id.data(), caller_id.size()}};
        const auto started = std::chrono::steady_clock::now();
        abi::StatusV1 result = Status(abi::kSTATUS_V1_FAILED);
        try {
            *response_size = response.size;
            result = endpoint->handler(
                endpoint->callback_user, &context, request, response, response_size);
            // Only a null destination is a size query. A reply must otherwise fit.
            if (result.code == abi::kSTATUS_V1_OK && response.data && *response_size > response.size) {
                result = Status(abi::kSTATUS_V1_BUFFER_TOO_SMALL);
            }
        } catch (...) {
            *response_size = 0;
            result = Status(abi::kSTATUS_V1_FAILED, abi::kIPC_ERROR_V1_NONE,
                "IPC provider callback failed");
        }
        const double milliseconds = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started).count();
        {
            std::scoped_lock lock(mutex_);
            ++endpoint->calls;
            if (result.code != abi::kSTATUS_V1_OK) ++endpoint->failures;
            try {
                endpoint->durations.push_back(milliseconds);
            } catch (const std::bad_alloc&) {
                // A missing timing sample must not discard a completed reply.
                return result;
            }
            if (endpoint->durations.size() > kMaximumMetricSamples) {
                endpoint->durations.pop_front();
            }
        }
        return result;
    }

    bool AddWaitEdge(const std::string& caller, const std::string& provider) {
        std::scoped_lock lock(wait_mutex_);
        std::vector<std::string> pending{provider};
        std::unordered_set<std::string> visited;
        while (!pending.empty()) {
            std::string cursor = std::move(pending.back());
            pending.pop_back();
            if (cursor == caller) return false;
            if (!visited.insert(cursor).second) continue;
            const auto found = wait_edges_.find(cursor);
            if (found == wait_edges_.end()) continue;
            for (const auto& [next, references] : found->second) {
                if (references != 0) pending.push_back(next);
            }
        }
        ++wait_edges_[caller][provider];
        return true;
    }

    void RemoveWaitEdge(const std::string& caller, const std::string& provider) noexcept {
        std::scoped_lock lock(wait_mutex_);
        const auto caller_edges = wait_edges_.find(caller);
        if (caller_edges == wait_edges_.end()) return;
        const auto edge = caller_edges->second.find(provider);
        if (edge == caller_edges->second.end()) return;
        if (--edge->second == 0) caller_edges->second.erase(edge);
        if (caller_edges->second.empty()) wait_edges_.erase(caller_edges);
    }

    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<Endpoint>> endpoints_;
    std::unordered_map<std::uint64_t, std::shared_ptr<Pending>> pending_;
    std::unordered_map<std::uint64_t, std::shared_ptr<Subscription>> subscriptions_;
    std::atomic_uint64_t next_request_id_{1};

private:
    void RunWorker(const std::stop_token stop) {
        std::unique_lock lock(queue_mutex_);
        while (!stop.stop_requested()) {
            queue_condition_.wait(lock, [&] { return stop.stop_requested() || !queue_.empty(); });
            if (stop.stop_requested()) break;
            std::function<void()> callback = std::move(queue_.front());
            queue_.pop();
            lock.unlock();
            try { if (callback) callback(); } catch (...) {}
            lock.lock();
        }
        while (!queue_.empty()) queue_.pop();
    }

    void RunTimeouts(const std::stop_token stop) {
        std::unique_lock lock(timeout_mutex_);
        while (!stop.stop_requested()) {
            if (timeouts_.empty()) {
                timeout_condition_.wait(lock, [&] {
                    return stop.stop_requested() || !timeouts_.empty();
                });
                continue;
            }
            const auto deadline = timeouts_.top().deadline;
            if (timeout_condition_.wait_until(lock, deadline) != std::cv_status::timeout) {
                continue;
            }
            TimeoutEntry entry = timeouts_.top();
            timeouts_.pop();
            lock.unlock();
            const auto pending = entry.pending.lock();
            if (pending && pending->request_id == entry.request_id) {
                CompletePending(pending, Status(abi::kSTATUS_V1_TIMEOUT, abi::kIPC_ERROR_V1_TIMEOUT,
                    "IPC request timed out"), {}, true);
            }
            lock.lock();
        }
        while (!timeouts_.empty()) timeouts_.pop();
    }

    IpcPost external_post_;
    std::mutex queue_mutex_;
    std::condition_variable queue_condition_;
    std::queue<std::function<void()>> queue_;
    std::jthread worker_;
    std::mutex timeout_mutex_;
    std::condition_variable timeout_condition_;
    std::priority_queue<TimeoutEntry, std::vector<TimeoutEntry>, EarlierTimeout> timeouts_;
    std::jthread timeout_worker_;
    std::mutex wait_mutex_;
    std::unordered_map<std::string, std::unordered_map<std::string, std::size_t>> wait_edges_;
};

IpcRegistry::IpcRegistry(IpcPost post) : impl_(std::make_shared<Impl>(std::move(post))) {}
IpcRegistry::~IpcRegistry() {
    // Queued callbacks retain Impl. Join while the owning thread still holds
    // its reference, so the final release cannot join the worker from itself.
    impl_->Stop();
}

bool IpcRegistry::IsWorkerThread() const noexcept {
    return impl_ != nullptr && impl_->IsWorkerThread();
}

abi::StatusV1 IpcRegistry::RegisterEndpoint(
    const IpcPluginOwner& owner,
    const abi::IpcEndpointDescriptorV1* descriptor,
    const abi::IpcRequestHandlerV1 request_handler,
    void* callback_user,
    abi::GenerationHandleV1* endpoint) noexcept {
    if (owner.scope == nullptr || descriptor == nullptr || endpoint == nullptr ||
        descriptor->struct_size < sizeof(*descriptor) || descriptor->endpoint_id.data == nullptr) {
        return Status(abi::kSTATUS_V1_INVALID_ARGUMENT);
    }
    const std::string_view id(descriptor->endpoint_id.data, descriptor->endpoint_id.size);
    const std::uint32_t request_modes = abi::kIPC_MODE_V1_SYNC_REQUEST |
        abi::kIPC_MODE_V1_ASYNC_REQUEST;
    const bool valid_modes = descriptor->modes != 0 &&
        (descriptor->modes & ~(request_modes | abi::kIPC_MODE_V1_EVENT)) == 0;
    const bool valid_affinity = descriptor->affinity <= abi::kIPC_AFFINITY_V1_RENDER;
    const bool valid_reentrancy = descriptor->reentrancy <= abi::kIPC_REENTRANCY_V1_ALLOW;
    if (!IsReverseDomainId(id) || descriptor->major_version == 0 || !valid_modes ||
        !valid_affinity || !valid_reentrancy || descriptor->timeout_milliseconds == 0 ||
        descriptor->timeout_milliseconds > kMaximumTimeoutMilliseconds ||
        descriptor->maximum_request_bytes > kMaximumPayloadBytes ||
        descriptor->maximum_response_bytes > kMaximumPayloadBytes ||
        descriptor->maximum_event_bytes > kMaximumPayloadBytes ||
        descriptor->maximum_queue_depth == 0 ||
        descriptor->maximum_queue_depth > kMaximumQueueDepth ||
        ((descriptor->modes & request_modes) != 0 &&
            (!HashPresent(descriptor->request_schema) ||
             !HashPresent(descriptor->response_schema) || request_handler == nullptr)) ||
        ((descriptor->modes & abi::kIPC_MODE_V1_EVENT) != 0 &&
            !HashPresent(descriptor->event_schema))) {
        return Status(abi::kSTATUS_V1_INVALID_ARGUMENT);
    }
    std::shared_ptr<Impl::Endpoint> state;
    try {
        state = std::make_shared<Impl::Endpoint>();
        state->owner = owner;
        state->id = std::string(id);
        state->major = descriptor->major_version;
        state->minor = descriptor->minor_version;
        state->request_schema = descriptor->request_schema;
        state->response_schema = descriptor->response_schema;
        state->event_schema = descriptor->event_schema;
        state->modes = descriptor->modes;
        state->affinity = descriptor->affinity;
        state->timeout_milliseconds = descriptor->timeout_milliseconds;
        state->reentrancy = descriptor->reentrancy;
        state->maximum_request_bytes = descriptor->maximum_request_bytes;
        state->maximum_response_bytes = descriptor->maximum_response_bytes;
        state->maximum_event_bytes = descriptor->maximum_event_bytes;
        state->maximum_queue_depth = descriptor->maximum_queue_depth;
        state->handler = request_handler;
        state->callback_user = callback_user;
        // An existing endpoint takes precedence even if the registering scope is stopping.
        {
            std::scoped_lock lock(impl_->mutex_);
            if (impl_->endpoints_.contains(state->id)) {
                return Status(abi::kSTATUS_V1_CONFLICT,
                    abi::kIPC_ERROR_V1_VERSION_MISMATCH, "IPC endpoint ID is already registered");
            }
        }
        const std::weak_ptr<Impl> weak_impl = impl_;
        state->token = owner.scope->Register(
            PluginResourceKind::Ipc, "ipc.endpoint:" + state->id,
            [weak_impl, state] {
                if (const auto impl = weak_impl.lock()) impl->RemoveEndpoint(state);
            });
        if (state->token == 0) {
            return Status(abi::kSTATUS_V1_UNAVAILABLE,
                abi::kIPC_ERROR_V1_STALE_GENERATION, "plugin scope is stopping");
        }
        bool inserted{};
        {
            std::scoped_lock lock(impl_->mutex_);
            // The scope may already have revoked this registration before publication.
            if (!state->active.load(std::memory_order_acquire)) {
                return Status(abi::kSTATUS_V1_UNAVAILABLE,
                    abi::kIPC_ERROR_V1_STALE_GENERATION, "IPC generation is stale");
            }
            inserted = impl_->endpoints_.emplace(state->id, state).second;
        }
        // Releasing a token invokes RemoveEndpoint, which takes the registry lock.
        if (!inserted) {
            static_cast<void>(owner.scope->Release(state->token));
            return Status(abi::kSTATUS_V1_CONFLICT,
                abi::kIPC_ERROR_V1_VERSION_MISMATCH, "IPC endpoint ID is already registered");
        }
        *endpoint = {state->token, owner.scope->Generation()};
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        if (state && state->token != 0) static_cast<void>(owner.scope->Release(state->token));
        return Status(abi::kSTATUS_V1_FAILED);
    }
}

abi::StatusV1 IpcRegistry::UnregisterEndpoint(
    const IpcPluginOwner& owner, const abi::GenerationHandleV1 endpoint) noexcept {
    std::shared_ptr<Impl::Endpoint> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        for (const auto& [id, candidate] : impl_->endpoints_) {
            if (candidate && candidate->token == endpoint.id) { state = candidate; break; }
        }
    }
    if (!state || !Owns(owner, state->owner.scope, endpoint, state->token)) {
        return Status(abi::kSTATUS_V1_NOT_FOUND,
            abi::kIPC_ERROR_V1_STALE_GENERATION, "IPC endpoint handle is stale");
    }
    return owner.scope->Release(endpoint.id)
        ? Status(abi::kSTATUS_V1_OK)
        : Status(abi::kSTATUS_V1_NOT_FOUND, abi::kIPC_ERROR_V1_STALE_GENERATION);
}

abi::StatusV1 IpcRegistry::Invoke(
    const IpcPluginOwner& owner,
    const IpcCallingDomain calling_domain,
    const abi::IpcEndpointSelectorV1* selector,
    const abi::ByteSpanV1 request,
    const abi::MutableByteSpanV1 response,
    std::size_t* response_size) noexcept try {
    abi::StatusV1 resolved{};
    const auto endpoint = impl_->Resolve(owner, selector, abi::kIPC_MODE_V1_SYNC_REQUEST, resolved);
    if (!endpoint) return resolved;
    if (response_size == nullptr || (response.data == nullptr && response.size != 0) ||
        !ValidSpan(request, endpoint->maximum_request_bytes) ||
        response.size > endpoint->maximum_response_bytes) {
        return Status(abi::kSTATUS_V1_INVALID_ARGUMENT);
    }
    if (calling_domain == IpcCallingDomain::Game || calling_domain == IpcCallingDomain::Render) {
        return Status(abi::kSTATUS_V1_UNAVAILABLE,
            abi::kIPC_ERROR_V1_MODE_UNAVAILABLE,
            "blocking IPC is forbidden on Game and Render domains");
    }
    const std::string& caller = owner.scope->Owner();
    const std::string& provider = endpoint->owner.scope->Owner();
    if (endpoint->reentrancy == abi::kIPC_REENTRANCY_V1_REJECT &&
        !impl_->AddWaitEdge(caller, provider)) {
        return Status(abi::kSTATUS_V1_CONFLICT,
            abi::kIPC_ERROR_V1_REENTRANT_CYCLE, "IPC reentrant cycle rejected");
    }
    struct EdgeGuard final {
        Impl* impl{};
        const std::string& caller;
        const std::string& provider;
        ~EdgeGuard() { if (impl) impl->RemoveWaitEdge(caller, provider); }
    } edge{endpoint->reentrancy == abi::kIPC_REENTRANCY_V1_REJECT ? impl_.get() : nullptr,
           caller, provider};
    const std::uint64_t request_id = impl_->next_request_id_.fetch_add(1);
    // Publish only the successful reply, regardless of the provider's thread.
    const auto publish = [&](abi::StatusV1 result, const std::uint8_t* data, std::size_t size) {
        *response_size = size;
        if (result.code == abi::kSTATUS_V1_OK && size != 0 && response.data) {
            std::memcpy(response.data, data, size);
        }
        return result;
    };
    if (endpoint->affinity == abi::kIPC_AFFINITY_V1_CALLER ||
        DomainForAffinity(endpoint->affinity) == calling_domain) {
        if (!response.size) return impl_->RunRequest(owner, endpoint, request_id, request, response, response_size);
        std::array<std::uint8_t, 256> local{};
        std::vector<std::uint8_t> large;
        if (response.size > local.size()) large.resize(response.size);
        auto* data = large.empty() ? local.data() : large.data();
        std::size_t size{};
        const auto result = impl_->RunRequest(owner, endpoint, request_id, request, {data, response.size}, &size);
        return publish(result, data, size);
    }
    const std::vector<std::uint8_t> bytes = CopySpan(request);
    auto response_bytes = std::make_shared<std::vector<std::uint8_t>>(response.size);
    auto produced_size = std::make_shared<std::size_t>();
    auto promise = std::make_shared<std::promise<abi::StatusV1>>();
    std::future<abi::StatusV1> future = promise->get_future();
    const auto reservation = impl_->ReserveQueue(endpoint);
    if (!reservation) {
        return Status(abi::kSTATUS_V1_UNAVAILABLE,
            abi::kIPC_ERROR_V1_QUEUE_FULL, "IPC endpoint queue is full");
    }
    const bool posted = impl_->Post(
        endpoint->affinity, endpoint->owner.scope->Owner(),
        endpoint->owner.scope->Generation(),
        [impl = impl_, owner, endpoint, request_id, bytes, response_bytes, produced_size,
         query = !response.data, waiter = std::weak_ptr{promise}, reservation] {
            // Do not start a queued operation after its synchronous caller timed out.
            const auto reply = waiter.lock();
            if (!reply) {
                reservation->Release();
                return;
            }
            std::uint8_t empty{};
            auto* data = response_bytes->empty() ? &empty : response_bytes->data();
            const auto result = impl->RunRequest(
                owner, endpoint, request_id, {bytes.data(), bytes.size()},
                {query ? nullptr : data, response_bytes->size()}, produced_size.get());
            reservation->Release();
            reply->set_value(result);
        });
    if (!posted) {
        return Status(abi::kSTATUS_V1_UNAVAILABLE,
            abi::kIPC_ERROR_V1_MODE_UNAVAILABLE, "IPC affinity dispatcher is unavailable");
    }
    if (future.wait_for(std::chrono::milliseconds(endpoint->timeout_milliseconds)) !=
        std::future_status::ready) {
        {
            std::scoped_lock lock(impl_->mutex_);
            ++endpoint->timeouts;
        }
        *response_size = 0;
        return Status(abi::kSTATUS_V1_TIMEOUT,
            abi::kIPC_ERROR_V1_TIMEOUT, "IPC request timed out");
    }
    const abi::StatusV1 result = future.get();
    return publish(result, response_bytes->data(), *produced_size);
} catch (...) {
    if (response_size) *response_size = 0;
    return Status(abi::kSTATUS_V1_FAILED);
}

abi::StatusV1 IpcRegistry::InvokeAsync(
    const IpcPluginOwner& owner,
    const abi::IpcEndpointSelectorV1* selector,
    const abi::ByteSpanV1 request,
    const abi::IpcCompletionCallbackV1 completion,
    void* completion_user,
    abi::GenerationHandleV1* pending_call) noexcept {
    abi::StatusV1 resolved{};
    const auto endpoint = impl_->Resolve(owner, selector, abi::kIPC_MODE_V1_ASYNC_REQUEST, resolved);
    if (!endpoint) return resolved;
    if (completion == nullptr || pending_call == nullptr ||
        !ValidSpan(request, endpoint->maximum_request_bytes)) {
        return Status(abi::kSTATUS_V1_INVALID_ARGUMENT);
    }
    const auto reservation = impl_->ReserveQueue(endpoint);
    if (!reservation) {
        return Status(abi::kSTATUS_V1_UNAVAILABLE,
            abi::kIPC_ERROR_V1_QUEUE_FULL, "IPC endpoint queue is full");
    }
    std::shared_ptr<Impl::Pending> pending;
    std::uint64_t token{};
    try {
        const std::vector<std::uint8_t> bytes = CopySpan(request);
        pending = std::make_shared<Impl::Pending>();
        pending->owner = owner;
        pending->endpoint = endpoint;
        pending->request_id = impl_->next_request_id_.fetch_add(1);
        pending->completion = completion;
        pending->completion_user = completion_user;
        const std::weak_ptr<Impl> weak_impl = impl_;
        token = owner.scope->Register(
            PluginResourceKind::Ipc, "ipc.pending:" + endpoint->id,
            [weak_impl, pending] {
                if (const auto impl = weak_impl.lock()) impl->RemovePending(pending);
            });
        if (token == 0) {
            return Status(abi::kSTATUS_V1_UNAVAILABLE,
                abi::kIPC_ERROR_V1_STALE_GENERATION, "plugin scope is stopping");
        }
        if (!impl_->Attach(impl_->pending_, pending, token)) {
            static_cast<void>(owner.scope->Release(token));
            return Status(abi::kSTATUS_V1_UNAVAILABLE,
                abi::kIPC_ERROR_V1_STALE_GENERATION, "IPC generation is stale");
        }
        const bool posted = impl_->Post(
            endpoint->affinity, endpoint->owner.scope->Owner(),
            endpoint->owner.scope->Generation(),
            [impl = impl_, pending, bytes, reservation] {
                if (!pending->active.load(std::memory_order_acquire) ||
                    pending->completion_claimed.load(std::memory_order_acquire)) {
                    reservation->Release();
                    return;
                }
                std::vector<std::uint8_t> response;
                std::size_t response_size{};
                abi::StatusV1 status = Status(abi::kSTATUS_V1_FAILED);
                try {
                    response.resize(pending->endpoint->maximum_response_bytes);
                    std::uint8_t empty{};
                    status = impl->RunRequest(
                        pending->owner, pending->endpoint, pending->request_id,
                        {bytes.data(), bytes.size()}, {response.empty() ? &empty : response.data(), response.size()},
                        &response_size);
                    if (status.code != abi::kSTATUS_V1_OK) {
                        response_size = 0;
                    }
                } catch (...) {
                    status = Status(
                        abi::kSTATUS_V1_FAILED, abi::kIPC_ERROR_V1_NONE,
                        "IPC request dispatch failed");
                }
                // Completion can immediately enqueue the next request at depth one.
                reservation->Release();
                impl->CompletePending(pending, status, {response.data(), response_size});
            });
        if (!posted) {
            static_cast<void>(owner.scope->Release(token));
            return Status(abi::kSTATUS_V1_UNAVAILABLE,
                abi::kIPC_ERROR_V1_MODE_UNAVAILABLE, "IPC affinity dispatcher is unavailable");
        }
        impl_->ScheduleTimeout(pending, endpoint->timeout_milliseconds);
        *pending_call = {token, owner.scope->Generation()};
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        if (token != 0) {
            static_cast<void>(owner.scope->Release(token));
        }
        return Status(abi::kSTATUS_V1_FAILED);
    }
}

abi::StatusV1 IpcRegistry::Cancel(
    const IpcPluginOwner& owner, const abi::GenerationHandleV1 pending_call) noexcept {
    std::shared_ptr<Impl::Pending> pending;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = impl_->pending_.find(pending_call.id);
        if (found != impl_->pending_.end()) pending = found->second;
    }
    if (!pending || !Owns(owner, pending->owner.scope, pending_call, pending->token)) {
        return Status(abi::kSTATUS_V1_NOT_FOUND,
            abi::kIPC_ERROR_V1_STALE_GENERATION, "IPC pending handle is stale");
    }
    return owner.scope->Release(pending_call.id)
        ? Status(abi::kSTATUS_V1_CANCELLED)
        : Status(abi::kSTATUS_V1_NOT_FOUND, abi::kIPC_ERROR_V1_STALE_GENERATION);
}

abi::StatusV1 IpcRegistry::Subscribe(
    const IpcPluginOwner& owner,
    const abi::IpcEndpointSelectorV1* selector,
    const abi::IpcEventCallbackV1 callback,
    void* callback_user,
    abi::GenerationHandleV1* subscription) noexcept {
    abi::StatusV1 resolved{};
    const auto endpoint = impl_->Resolve(owner, selector, abi::kIPC_MODE_V1_EVENT, resolved);
    if (!endpoint) return resolved;
    if (callback == nullptr || subscription == nullptr) {
        return Status(abi::kSTATUS_V1_INVALID_ARGUMENT);
    }
    std::shared_ptr<Impl::Subscription> state;
    std::uint64_t token{};
    try {
        state = std::make_shared<Impl::Subscription>();
        state->owner = owner;
        state->endpoint = endpoint;
        state->callback = callback;
        state->callback_user = callback_user;
        const std::weak_ptr<Impl> weak_impl = impl_;
        token = owner.scope->Register(
            PluginResourceKind::Ipc, "ipc.subscription:" + endpoint->id,
            [weak_impl, state] {
                if (const auto impl = weak_impl.lock()) impl->RemoveSubscription(state);
            });
        if (token == 0) {
            return Status(abi::kSTATUS_V1_UNAVAILABLE,
                abi::kIPC_ERROR_V1_STALE_GENERATION, "plugin scope is stopping");
        }
        if (!impl_->Attach(impl_->subscriptions_, state, token)) {
            static_cast<void>(owner.scope->Release(token));
            return Status(abi::kSTATUS_V1_UNAVAILABLE,
                abi::kIPC_ERROR_V1_STALE_GENERATION, "IPC generation is stale");
        }
        *subscription = {token, owner.scope->Generation()};
        return Status(abi::kSTATUS_V1_OK);
    } catch (...) {
        if (token != 0) static_cast<void>(owner.scope->Release(token));
        return Status(abi::kSTATUS_V1_FAILED);
    }
}

abi::StatusV1 IpcRegistry::Unsubscribe(
    const IpcPluginOwner& owner, const abi::GenerationHandleV1 subscription) noexcept {
    std::shared_ptr<Impl::Subscription> state;
    {
        std::scoped_lock lock(impl_->mutex_);
        const auto found = impl_->subscriptions_.find(subscription.id);
        if (found != impl_->subscriptions_.end()) state = found->second;
    }
    if (!state || !Owns(owner, state->owner.scope, subscription, state->token)) {
        return Status(abi::kSTATUS_V1_NOT_FOUND,
            abi::kIPC_ERROR_V1_STALE_GENERATION, "IPC subscription handle is stale");
    }
    return owner.scope->Release(subscription.id)
        ? Status(abi::kSTATUS_V1_OK)
        : Status(abi::kSTATUS_V1_NOT_FOUND, abi::kIPC_ERROR_V1_STALE_GENERATION);
}

abi::StatusV1 IpcRegistry::Publish(
    const IpcPluginOwner& owner,
    const abi::GenerationHandleV1 endpoint_handle,
    const abi::ByteSpanV1 event) noexcept try {
    std::shared_ptr<Impl::Endpoint> endpoint;
    std::vector<std::shared_ptr<Impl::Subscription>> subscribers;
    {
        std::scoped_lock lock(impl_->mutex_);
        for (const auto& [id, candidate] : impl_->endpoints_) {
            if (candidate && candidate->token == endpoint_handle.id) {
                endpoint = candidate;
                break;
            }
        }
        if (endpoint) {
            for (const auto& [token, candidate] : impl_->subscriptions_) {
                if (candidate && candidate->endpoint == endpoint &&
                    candidate->active.load(std::memory_order_acquire)) {
                    subscribers.push_back(candidate);
                }
            }
        }
    }
    if (!endpoint || !Owns(owner, endpoint->owner.scope, endpoint_handle, endpoint->token)) {
        return Status(abi::kSTATUS_V1_NOT_FOUND,
            abi::kIPC_ERROR_V1_STALE_GENERATION, "IPC endpoint handle is stale");
    }
    if ((endpoint->modes & abi::kIPC_MODE_V1_EVENT) == 0 ||
        !ValidSpan(event, endpoint->maximum_event_bytes)) {
        return Status(abi::kSTATUS_V1_INVALID_ARGUMENT);
    }
    const std::vector<std::uint8_t> bytes = CopySpan(event);
    for (const auto& subscriber : subscribers) {
        const auto reservation = impl_->ReserveQueue(endpoint);
        if (!reservation) {
            return Status(abi::kSTATUS_V1_UNAVAILABLE,
                abi::kIPC_ERROR_V1_QUEUE_FULL, "IPC endpoint queue is full");
        }
        const bool posted = impl_->Post(
            endpoint->affinity, subscriber->owner.scope->Owner(),
            subscriber->owner.scope->Generation(),
            [impl = impl_, endpoint, subscriber, bytes, reservation] {
                auto lease = subscriber->owner.scope->AcquireCallback(
                    subscriber->owner.scope->Generation());
                if (lease && endpoint->active.load(std::memory_order_acquire) &&
                    subscriber->active.load(std::memory_order_acquire)) {
                    try {
                        subscriber->callback(
                            subscriber->callback_user,
                            {endpoint->id.data(), endpoint->id.size()},
                            {bytes.data(), bytes.size()});
                    } catch (...) {}
                }
                reservation->Release();
            });
        if (!posted) {
            return Status(abi::kSTATUS_V1_UNAVAILABLE,
                abi::kIPC_ERROR_V1_MODE_UNAVAILABLE, "IPC affinity dispatcher is unavailable");
        }
    }
    {
        std::scoped_lock lock(impl_->mutex_);
        ++endpoint->events;
    }
    return Status(abi::kSTATUS_V1_OK);
} catch (...) {
    return Status(abi::kSTATUS_V1_FAILED);
}

IpcDiagnostics IpcRegistry::Snapshot() const noexcept {
    IpcDiagnostics result;
    try {
        std::scoped_lock lock(impl_->mutex_);
        result.endpoints.reserve(impl_->endpoints_.size());
        for (const auto& [id, endpoint] : impl_->endpoints_) {
            if (!endpoint || !endpoint->active.load(std::memory_order_acquire)) continue;
            IpcEndpointDiagnostics view;
            view.id = id;
            view.provider = endpoint->owner.scope->Owner();
            view.consumers.assign(endpoint->consumers.begin(), endpoint->consumers.end());
            std::sort(view.consumers.begin(), view.consumers.end());
            view.request_schema_hash = HashHex(endpoint->request_schema);
            view.response_schema_hash = HashHex(endpoint->response_schema);
            view.event_schema_hash = HashHex(endpoint->event_schema);
            view.generation = endpoint->owner.scope->Generation();
            view.major_version = endpoint->major;
            view.minor_version = endpoint->minor;
            view.modes = endpoint->modes;
            view.affinity = endpoint->affinity;
            view.calls = endpoint->calls;
            view.failures = endpoint->failures;
            view.timeouts = endpoint->timeouts;
            view.events = endpoint->events;
            view.pending_calls = static_cast<std::size_t>(std::count_if(
                impl_->pending_.begin(), impl_->pending_.end(), [&](const auto& entry) {
                    return entry.second && entry.second->endpoint == endpoint;
                }));
            view.subscriptions = static_cast<std::size_t>(std::count_if(
                impl_->subscriptions_.begin(), impl_->subscriptions_.end(), [&](const auto& entry) {
                    return entry.second && entry.second->endpoint == endpoint;
                }));
            if (!endpoint->durations.empty()) {
                std::vector<double> samples(endpoint->durations.begin(), endpoint->durations.end());
                std::sort(samples.begin(), samples.end());
                const std::size_t index = static_cast<std::size_t>(
                    std::ceil(0.95 * static_cast<double>(samples.size()))) - 1U;
                view.p95_milliseconds = samples[(std::min)(index, samples.size() - 1U)];
            }
            result.endpoints.push_back(std::move(view));
        }
        std::sort(result.endpoints.begin(), result.endpoints.end(),
            [](const IpcEndpointDiagnostics& left, const IpcEndpointDiagnostics& right) {
                return left.id < right.id;
            });
    } catch (...) {}
    return result;
}

ABC_NAMESPACE_END
