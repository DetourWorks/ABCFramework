#pragma once

#include <abc/brand_config.hpp>

#include "abc/plugin_scope.hpp"
#include <abc/brand_abi_aliases.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN

enum class IpcCallingDomain : std::uint8_t {
    Unknown,
    Lifecycle,
    Worker,
    Game,
    Render,
};

struct IpcPluginOwner final {
    std::shared_ptr<PluginScope> scope;
    std::vector<std::string> dependencies;
};

struct IpcEndpointDiagnostics final {
    std::string id;
    std::string provider;
    std::vector<std::string> consumers;
    std::string request_schema_hash;
    std::string response_schema_hash;
    std::string event_schema_hash;
    std::uint64_t generation{};
    std::uint32_t major_version{};
    std::uint32_t minor_version{};
    std::uint32_t modes{};
    std::uint32_t affinity{};
    std::uint64_t calls{};
    std::uint64_t failures{};
    std::uint64_t timeouts{};
    std::uint64_t events{};
    std::size_t subscriptions{};
    std::size_t pending_calls{};
    double p95_milliseconds{};
};

struct IpcDiagnostics final {
    std::vector<IpcEndpointDiagnostics> endpoints;
};

using IpcPost = std::function<bool(
    std::uint32_t affinity,
    std::string owner,
    std::uint64_t generation,
    std::function<void()> callback)>;

class IpcRegistry final {
public:
    explicit IpcRegistry(IpcPost post = {});
    ~IpcRegistry();
    [[nodiscard]] bool IsWorkerThread() const noexcept;

    IpcRegistry(const IpcRegistry&) = delete;
    IpcRegistry& operator=(const IpcRegistry&) = delete;

    [[nodiscard]] abi::StatusV1 RegisterEndpoint(
        const IpcPluginOwner& owner,
        const abi::IpcEndpointDescriptorV1* descriptor,
        abi::IpcRequestHandlerV1 request_handler,
        void* callback_user,
        abi::GenerationHandleV1* endpoint) noexcept;
    [[nodiscard]] abi::StatusV1 UnregisterEndpoint(
        const IpcPluginOwner& owner, abi::GenerationHandleV1 endpoint) noexcept;
    [[nodiscard]] abi::StatusV1 Invoke(
        const IpcPluginOwner& owner,
        IpcCallingDomain calling_domain,
        const abi::IpcEndpointSelectorV1* selector,
        abi::ByteSpanV1 request,
        abi::MutableByteSpanV1 response,
        std::size_t* response_size) noexcept;
    [[nodiscard]] abi::StatusV1 InvokeAsync(
        const IpcPluginOwner& owner,
        const abi::IpcEndpointSelectorV1* selector,
        abi::ByteSpanV1 request,
        abi::IpcCompletionCallbackV1 completion,
        void* completion_user,
        abi::GenerationHandleV1* pending_call) noexcept;
    [[nodiscard]] abi::StatusV1 Cancel(
        const IpcPluginOwner& owner, abi::GenerationHandleV1 pending_call) noexcept;
    [[nodiscard]] abi::StatusV1 Subscribe(
        const IpcPluginOwner& owner,
        const abi::IpcEndpointSelectorV1* selector,
        abi::IpcEventCallbackV1 callback,
        void* callback_user,
        abi::GenerationHandleV1* subscription) noexcept;
    [[nodiscard]] abi::StatusV1 Unsubscribe(
        const IpcPluginOwner& owner, abi::GenerationHandleV1 subscription) noexcept;
    [[nodiscard]] abi::StatusV1 Publish(
        const IpcPluginOwner& owner,
        abi::GenerationHandleV1 endpoint,
        abi::ByteSpanV1 event) noexcept;
    [[nodiscard]] IpcDiagnostics Snapshot() const noexcept;

private:
    class Impl;
    std::shared_ptr<Impl> impl_;
};

ABC_NAMESPACE_END
