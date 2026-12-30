#pragma once

/// @file gateway_network_runtime.hpp
/// @brief Network transport runtime binding GameNetworkManager (TCP, WebSocket,
///        QUIC, DTLS) to GatewayServer and downstream gRPC microservice clients.

#include "cgs/foundation/game_network_manager.hpp"
#include "cgs/foundation/game_result.hpp"
#include "cgs/service/game_node_router.hpp"
#include "cgs/service/service_rpc.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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

    /// Poll connected Game/Lobby server-push streams for reverse delivery.
    bool enablePushStreaming = true;

    /// Interval between idle push-stream poll cycles.
    std::chrono::milliseconds pushPollInterval{10};

    /// Deterministically fail over to another healthy Game node when a pinned node
    /// is marked unhealthy or returns RpcUnavailable.
    bool allowNodeFailover = true;

    /// Optional GatewayPushService unary RPC listener for direct batch pushes.
    bool enablePushServer = false;
    std::string pushBindAddress = "127.0.0.1";
    uint16_t pushPort = 0;
    RpcTlsConfig pushRpcTls;

    /// Periodic maintenance timer evicting expired auth / idle sessions and sending pings.
    bool enableMaintenanceTimer = true;
    std::chrono::milliseconds maintenanceInterval{1000};
    std::chrono::milliseconds heartbeatInterval{30000};
};

/// Wires client-facing GameNetworkManager listeners to GatewayServer routing
/// decisions, stateful sticky GameNodeRouter, and reverse push RPC delivery.
class GatewayNetworkRuntime {
public:
    GatewayNetworkRuntime(std::shared_ptr<GatewayServer> gateway,
                          GatewayNetworkConfig netConfig,
                          std::shared_ptr<GameGrpcClient> gameClient = nullptr,
                          std::shared_ptr<LobbyGrpcClient> lobbyClient = nullptr);
    ~GatewayNetworkRuntime();

    GatewayNetworkRuntime(const GatewayNetworkRuntime&) = delete;
    GatewayNetworkRuntime& operator=(const GatewayNetworkRuntime&) = delete;

    /// Register or update a named GameServer gRPC client for sticky routing & push polling.
    void registerGameNode(std::string nodeId,
                          std::shared_ptr<GameGrpcClient> client,
                          bool healthy = true);

    /// Unregister a named GameServer gRPC client.
    void unregisterGameNode(const std::string& nodeId);

    [[nodiscard]] GameNodeRouter& gameNodeRouter() noexcept;
    [[nodiscard]] const GameNodeRouter& gameNodeRouter() const noexcept;

    /// Start all enabled client protocol listeners and push delivery workers.
    [[nodiscard]] cgs::foundation::GameResult<void> start();

    /// Stop push delivery workers, listeners, and disconnect client sessions.
    void stop();

    [[nodiscard]] bool isRunning() const noexcept;

    /// Return the actual bound port for an enabled protocol (0 if not running).
    [[nodiscard]] uint16_t boundPort(cgs::foundation::Protocol protocol) const;

    /// Return the bound port of the optional GatewayPushServer (0 if disabled).
    [[nodiscard]] uint16_t boundPushRpcPort() const noexcept;

    /// Initiate a live server transfer to `targetGameNode`, sending `ServerTransfer`.
    [[nodiscard]] cgs::foundation::GameResult<void> initiateClientTransfer(
        cgs::foundation::SessionId sessionId,
        const std::string& targetGameNode,
        uint32_t targetInstanceId = 0);

    /// Deliver a ServerPushBatch directly to connected sessions (or by userId lookup).
    /// Returns the number of individual client sends accepted.
    [[nodiscard]] uint64_t deliverPushBatch(const ServerPushBatch& batch);

    /// Direct access to the underlying GameNetworkManager (e.g. backpressure metrics).
    [[nodiscard]] cgs::foundation::GameNetworkManager& networkManager() noexcept;

    /// Total frames forwarded to downstream gRPC services.
    [[nodiscard]] uint64_t forwardedFrames() const noexcept;

    /// Total server-pushed frames delivered to client sessions.
    [[nodiscard]] uint64_t pushedFrames() const noexcept;

private:
    void pollPushStreamsOnce();
    void runMaintenanceCycle(bool emitHeartbeats);

    std::shared_ptr<GatewayServer> gateway_;
    GatewayNetworkConfig config_;
    std::shared_ptr<GameGrpcClient> gameClient_;
    std::shared_ptr<LobbyGrpcClient> lobbyClient_;
    GameNodeRouter router_;
    cgs::foundation::GameNetworkManager network_;
    std::unique_ptr<GatewayPushServer> pushServer_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> forwardedFrames_{0};
    std::atomic<uint64_t> pushedFrames_{0};
    bool callbacksWired_ = false;

    std::mutex pushMu_;
    std::condition_variable pushCv_;
    bool pushStop_ = false;
    std::thread pushThread_;

    std::mutex maintMu_;
    std::condition_variable maintCv_;
    bool maintStop_ = false;
    std::thread maintThread_;
};

}  // namespace cgs::service
