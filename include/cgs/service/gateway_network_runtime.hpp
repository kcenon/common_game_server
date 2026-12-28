#pragma once

/// @file gateway_network_runtime.hpp
/// @brief Network transport runtime binding GameNetworkManager (TCP, WebSocket,
///        QUIC, DTLS) to GatewayServer and downstream gRPC microservice clients.

#include "cgs/foundation/game_network_manager.hpp"
#include "cgs/foundation/game_result.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace cgs::service {

class GatewayServer;
class GameGrpcClient;
class LobbyGrpcClient;

/// Listener configuration for GatewayNetworkRuntime.
struct GatewayNetworkConfig {
    bool enableTcp = true;
    uint16_t tcpPort = 8080;
    bool useTcpTls = false;

    bool enableWebSocket = false;
    uint16_t webSocketPort = 8081;

    bool enableQuic = false;
    uint16_t quicPort = 0;

    bool enableDtls = false;
    uint16_t dtlsPort = 0;

    /// Shared TLS configuration for TCP-TLS, QUIC, and DTLS listeners.
    cgs::foundation::TlsConfig tls;

    /// Per-session bounded outbound queue limit for backpressure.
    std::size_t maxPendingOutboundMessages = 256;
};

/// Wires client-facing GameNetworkManager listeners to GatewayServer routing
/// decisions and downstream Game/Lobby gRPC clients.
class GatewayNetworkRuntime {
public:
    GatewayNetworkRuntime(std::shared_ptr<GatewayServer> gateway,
                          GatewayNetworkConfig netConfig,
                          std::shared_ptr<GameGrpcClient> gameClient = nullptr,
                          std::shared_ptr<LobbyGrpcClient> lobbyClient = nullptr);
    ~GatewayNetworkRuntime();

    GatewayNetworkRuntime(const GatewayNetworkRuntime&) = delete;
    GatewayNetworkRuntime& operator=(const GatewayNetworkRuntime&) = delete;

    /// Start all enabled client protocol listeners.
    [[nodiscard]] cgs::foundation::GameResult<void> start();

    /// Stop all listeners and disconnect client sessions.
    void stop();

    [[nodiscard]] bool isRunning() const noexcept;

    /// Return the actual bound port for an enabled protocol (0 if not running).
    [[nodiscard]] uint16_t boundPort(cgs::foundation::Protocol protocol) const;

    /// Direct access to the underlying GameNetworkManager (e.g. backpressure metrics).
    [[nodiscard]] cgs::foundation::GameNetworkManager& networkManager() noexcept;

    /// Total frames forwarded to downstream gRPC services.
    [[nodiscard]] uint64_t forwardedFrames() const noexcept;

private:
    std::shared_ptr<GatewayServer> gateway_;
    GatewayNetworkConfig config_;
    std::shared_ptr<GameGrpcClient> gameClient_;
    std::shared_ptr<LobbyGrpcClient> lobbyClient_;
    cgs::foundation::GameNetworkManager network_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> forwardedFrames_{0};
    bool callbacksWired_ = false;
};

}  // namespace cgs::service
