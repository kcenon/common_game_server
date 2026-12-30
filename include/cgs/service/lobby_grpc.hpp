#pragma once

/// @file lobby_grpc.hpp
/// @brief gRPC server and client adapters for cgs.lobby.v1.LobbyService.

#include "cgs/foundation/game_result.hpp"
#include "cgs/service/lobby_types.hpp"
#include "cgs/service/service_rpc.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace cgs::service {

class LobbyServer;

/// Exposes a LobbyServer instance over gRPC (HTTP/2 + TLS).
///
/// Registers:
/// - `/cgs.lobby.v1.LobbyService/EnqueuePlayer`
/// - `/cgs.lobby.v1.LobbyService/DequeuePlayer`
/// - `/cgs.lobby.v1.LobbyService/CreateParty`
/// - `/cgs.lobby.v1.LobbyService/AddPartyMember`
/// - `/cgs.lobby.v1.LobbyService/EnqueueParty`
/// - `/cgs.lobby.v1.LobbyService/ProcessMatchmaking`
/// - `/cgs.lobby.v1.LobbyService/GetStats`
/// - `/cgs.lobby.v1.LobbyService/ForwardClientFrame`
/// - `/cgs.lobby.v1.LobbyService/StreamPushFrames`
class LobbyGrpcServer {
public:
    static constexpr std::string_view kServiceName = "cgs.lobby.v1.LobbyService";

    LobbyGrpcServer(std::shared_ptr<LobbyServer> lobbyServer,
                    ServiceRpcServerConfig rpcConfig = {});
    ~LobbyGrpcServer();

    LobbyGrpcServer(const LobbyGrpcServer&) = delete;
    LobbyGrpcServer& operator=(const LobbyGrpcServer&) = delete;

    [[nodiscard]] cgs::foundation::GameResult<void> start();
    void stop();

    /// Override default client-frame forwarding handler (default handles 0x0201 -> 0x0202).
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

private:
    std::shared_ptr<LobbyServer> lobbyServer_;
    mutable std::mutex frameHandlerMu_;
    ClientFrameHandler frameHandler_;
    PushStreamQueue pushQueue_;
    ServiceRpcServer rpcServer_;
};

/// Persistent multiplexed gRPC client for cgs.lobby.v1.LobbyService.
class LobbyGrpcClient {
public:
    explicit LobbyGrpcClient(ServiceRpcClientConfig rpcConfig);
    ~LobbyGrpcClient();

    LobbyGrpcClient(const LobbyGrpcClient&) = delete;
    LobbyGrpcClient& operator=(const LobbyGrpcClient&) = delete;

    [[nodiscard]] cgs::foundation::GameResult<void> connect();
    void disconnect();
    [[nodiscard]] bool isConnected() const noexcept;
    [[nodiscard]] cgs::foundation::GameResult<bool> checkHealth() const;

    [[nodiscard]] cgs::foundation::GameResult<void> enqueuePlayer(uint64_t playerId,
                                                                  PlayerRating rating,
                                                                  GameMode mode = GameMode::Duel,
                                                                  Region region = Region::Any);

    [[nodiscard]] cgs::foundation::GameResult<bool> dequeuePlayer(uint64_t playerId);

    [[nodiscard]] cgs::foundation::GameResult<PartyId> createParty(uint64_t leaderId,
                                                                   const std::string& leaderName,
                                                                   PlayerRating leaderRating);

    [[nodiscard]] cgs::foundation::GameResult<void> addPartyMember(PartyId partyId,
                                                                   uint64_t playerId,
                                                                   const std::string& name,
                                                                   PlayerRating rating);

    [[nodiscard]] cgs::foundation::GameResult<void> enqueueParty(PartyId partyId);

    [[nodiscard]] cgs::foundation::GameResult<std::vector<MatchResult>> processMatchmaking();

    [[nodiscard]] cgs::foundation::GameResult<LobbyStats> getStats();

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
