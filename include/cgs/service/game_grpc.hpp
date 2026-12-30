#pragma once

/// @file game_grpc.hpp
/// @brief gRPC server and client adapters for cgs.game.v1.GameService.

#include "cgs/ecs/entity.hpp"
#include "cgs/foundation/game_result.hpp"
#include "cgs/foundation/types.hpp"
#include "cgs/service/game_server.hpp"
#include "cgs/service/service_rpc.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace cgs::service {

/// Exposes a GameServer instance over gRPC (HTTP/2 + TLS).
///
/// Registers:
/// - `/cgs.game.v1.GameService/CreateInstance`
/// - `/cgs.game.v1.GameService/DestroyInstance`
/// - `/cgs.game.v1.GameService/AddPlayer`
/// - `/cgs.game.v1.GameService/RemovePlayer`
/// - `/cgs.game.v1.GameService/TransferPlayer`
/// - `/cgs.game.v1.GameService/GetStats`
/// - `/cgs.game.v1.GameService/ForwardClientFrame`
/// - `/cgs.game.v1.GameService/StreamPushFrames`
class GameGrpcServer {
public:
    static constexpr std::string_view kServiceName = "cgs.game.v1.GameService";

    GameGrpcServer(std::shared_ptr<GameServer> gameServer, ServiceRpcServerConfig rpcConfig = {});
    ~GameGrpcServer();

    GameGrpcServer(const GameGrpcServer&) = delete;
    GameGrpcServer& operator=(const GameGrpcServer&) = delete;

    [[nodiscard]] cgs::foundation::GameResult<void> start();
    void stop();

    /// Override default client-frame forwarding handler (default handles 0x0101 -> 0x0102).
    void setClientFrameHandler(ClientFrameHandler handler);

    /// Enqueue a server-initiated frame onto the outbound push stream.
    bool enqueuePushFrame(ServerPushFrame frame);

    /// Enqueue a batch of server-initiated frames onto the outbound push stream.
    std::size_t enqueuePushBatch(const ServerPushBatch& batch);

    [[nodiscard]] std::size_t pendingPushCount() const;
    [[nodiscard]] uint64_t droppedPushCount() const noexcept;

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] uint16_t boundPort() const noexcept;
    [[nodiscard]] const std::string& activeCertPath() const noexcept;
    void setServing(bool serving);
    [[nodiscard]] uint64_t requestCount() const noexcept;
    [[nodiscard]] uint64_t tracedRequestCount() const noexcept;
    [[nodiscard]] uint64_t forwardedFrameCount() const noexcept;

private:
    std::shared_ptr<GameServer> gameServer_;
    mutable std::mutex frameHandlerMu_;
    ClientFrameHandler frameHandler_;
    std::atomic<uint64_t> forwardedFrameCount_{0};
    PushStreamQueue pushQueue_;
    ServiceRpcServer rpcServer_;
};

/// Persistent multiplexed gRPC client for cgs.game.v1.GameService.
class GameGrpcClient {
public:
    explicit GameGrpcClient(ServiceRpcClientConfig rpcConfig);
    ~GameGrpcClient();

    GameGrpcClient(const GameGrpcClient&) = delete;
    GameGrpcClient& operator=(const GameGrpcClient&) = delete;

    [[nodiscard]] cgs::foundation::GameResult<void> connect();
    void disconnect();
    [[nodiscard]] bool isConnected() const noexcept;
    [[nodiscard]] cgs::foundation::GameResult<bool> checkHealth() const;

    [[nodiscard]] cgs::foundation::GameResult<uint32_t> createInstance(uint32_t mapId,
                                                                       uint32_t maxPlayers = 100);

    [[nodiscard]] cgs::foundation::GameResult<void> destroyInstance(uint32_t instanceId);

    [[nodiscard]] cgs::foundation::GameResult<cgs::ecs::Entity> addPlayer(
        cgs::foundation::PlayerId playerId, uint32_t instanceId);

    [[nodiscard]] cgs::foundation::GameResult<void> removePlayer(
        cgs::foundation::PlayerId playerId);

    [[nodiscard]] cgs::foundation::GameResult<void> transferPlayer(
        cgs::foundation::PlayerId playerId, uint32_t targetInstanceId);

    [[nodiscard]] cgs::foundation::GameResult<GameServerStats> getStats();

    [[nodiscard]] cgs::foundation::GameResult<ForwardedFrameReply> forwardClientFrame(
        uint64_t sessionId, uint64_t userId, uint16_t opcode, const std::vector<uint8_t>& payload);

    /// Pull queued outbound push frames from the server-streaming push RPC.
    [[nodiscard]] cgs::foundation::GameResult<std::vector<ServerPushFrame>> pullPushStream(
        uint32_t maxFrames = 64,
        std::chrono::milliseconds waitTimeout = std::chrono::milliseconds(50));

private:
    ServiceRpcClient rpcClient_;
};

}  // namespace cgs::service
