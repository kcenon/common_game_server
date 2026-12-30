#pragma once

/// @file lobby_matchmaking_coordinator.hpp
/// @brief Periodic matchmaking worker orchestrating match formation, GameServer
///        instance allocation, and Gateway push notifications.

#include "cgs/service/lobby_types.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace cgs::service {

class GameGrpcClient;
class GatewayPushClient;
class LobbyGrpcServer;
class LobbyServer;

/// Lobby protocol opcodes routed across Gateway <-> Lobby/Clients (0x0200-0x02FF).
namespace LobbyOpcode {
constexpr uint16_t QueueRequest = 0x0201;
constexpr uint16_t QueueAck = 0x0202;
constexpr uint16_t MatchReady = 0x0210;
}  // namespace LobbyOpcode

/// Named GameServer client handle registered with the lobby coordinator.
struct LobbyGameNode {
    std::string nodeId;
    std::shared_ptr<GameGrpcClient> client;
};

/// Configuration for LobbyMatchmakingCoordinator.
struct LobbyMatchmakingConfig {
    /// Period between automatic matchmaking ticks.
    std::chrono::milliseconds tickInterval{500};

    /// Map ID allocated on the selected GameServer when a match forms.
    uint32_t defaultMapId = 1;

    /// Capacity limit passed to GameGrpcClient::createInstance().
    uint32_t defaultMaxPlayers = 100;
};

/// Runs a cancellable matchmaking ticker over LobbyServer, allocates or
/// populates instances on GameServer via gRPC, and notifies matched players
/// through Gateway push RPCs (`assignGameNode` + `assignInstanceId`).
class LobbyMatchmakingCoordinator {
public:
    LobbyMatchmakingCoordinator(std::shared_ptr<LobbyServer> lobbyServer,
                                LobbyMatchmakingConfig config = {},
                                LobbyGrpcServer* lobbyGrpc = nullptr,
                                std::shared_ptr<GatewayPushClient> gatewayPush = nullptr,
                                std::vector<LobbyGameNode> gameNodes = {});
    ~LobbyMatchmakingCoordinator();

    LobbyMatchmakingCoordinator(const LobbyMatchmakingCoordinator&) = delete;
    LobbyMatchmakingCoordinator& operator=(const LobbyMatchmakingCoordinator&) = delete;

    /// Start the periodic matchmaking ticker thread.
    void start();

    /// Stop the periodic matchmaking ticker thread and wait for exit.
    void stop();

    [[nodiscard]] bool isRunning() const noexcept;

    /// Execute one matchmaking & placement pass synchronously.
    std::vector<MatchResult> runOnce();

    [[nodiscard]] uint64_t matchesPlaced() const noexcept;

private:
    std::shared_ptr<LobbyServer> lobbyServer_;
    LobbyMatchmakingConfig config_;
    LobbyGrpcServer* lobbyGrpc_ = nullptr;
    std::shared_ptr<GatewayPushClient> gatewayPush_;
    std::vector<LobbyGameNode> gameNodes_;

    std::atomic<std::size_t> nextNodeIdx_{0};
    std::atomic<uint64_t> matchesPlaced_{0};

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool running_ = false;
    bool stopRequested_ = false;
    std::thread worker_;
};

}  // namespace cgs::service
