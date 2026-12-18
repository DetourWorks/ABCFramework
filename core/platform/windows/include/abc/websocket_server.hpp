#pragma once

#include <abc/brand_abi_aliases.hpp>

#include <cstdint>
#include <memory>
#include <string_view>

ABC_NAMESPACE_BEGIN

// General Runtime-owned local WebSocket broadcaster. It deliberately has no
// game or Profile dependency so any permitted plugin can publish text frames.
class WebSocketServer final {
public:
    explicit WebSocketServer(std::uint16_t port = 14514U);
    ~WebSocketServer();

    WebSocketServer(const WebSocketServer&) = delete;
    WebSocketServer& operator=(const WebSocketServer&) = delete;

    [[nodiscard]] bool Start() noexcept;
    void Stop() noexcept;
    [[nodiscard]] bool PublishText(std::string_view message) noexcept;
    // Queues a listener rebind for the Runtime-owned socket worker.
    [[nodiscard]] bool RequestPortChange(std::uint16_t port) noexcept;
    [[nodiscard]] abi::WebSocketServerInfoV1 Snapshot() const noexcept;
    [[nodiscard]] const abi::WebSocketServiceV1* Service() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

ABC_NAMESPACE_END
