/// @file lobby_matchmaking_coordinator.cpp
/// @brief LobbyMatchmakingCoordinator implementation.

#include "cgs/service/lobby_matchmaking_coordinator.hpp"

#include "cgs/foundation/game_metrics.hpp"
#include "cgs/foundation/types.hpp"
#include "cgs/service/game_grpc.hpp"
#include "cgs/service/lobby_grpc.hpp"
#include "cgs/service/lobby_server.hpp"
#include "cgs/service/service_rpc.hpp"

#include <algorithm>
#include <string>

namespace cgs::service {

namespace {

void appendU32LE(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

void appendU64LE(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

std::vector<uint8_t> encodeMatchReadyPayload(uint64_t matchId,
                                             const std::string& nodeId,
                                             uint32_t instanceId) {
    std::vector<uint8_t> out;
    out.reserve(16 + nodeId.size());
    appendU64LE(out, matchId);
    appendU32LE(out, instanceId);
    appendU32LE(out, static_cast<uint32_t>(nodeId.size()));
    out.insert(out.end(), nodeId.begin(), nodeId.end());
    return out;
}

}  // namespace

LobbyMatchmakingCoordinator::LobbyMatchmakingCoordinator(
    std::shared_ptr<LobbyServer> lobbyServer,
    LobbyMatchmakingConfig config,
    LobbyGrpcServer* lobbyGrpc,
    std::shared_ptr<GatewayPushClient> gatewayPush,
    std::vector<LobbyGameNode> gameNodes)
    : lobbyServer_(std::move(lobbyServer)),
      config_(config),
      lobbyGrpc_(lobbyGrpc),
      gatewayPush_(std::move(gatewayPush)),
      gameNodes_(std::move(gameNodes)) {}

LobbyMatchmakingCoordinator::~LobbyMatchmakingCoordinator() {
    stop();
}

void LobbyMatchmakingCoordinator::start() {
    std::lock_guard<std::mutex> lock(mu_);
    if (running_) {
        return;
    }
    stopRequested_ = false;
    running_ = true;
    const auto interval = std::max(std::chrono::milliseconds(10), config_.tickInterval);
    worker_ = std::thread([this, interval]() {
        while (true) {
            {
                std::unique_lock<std::mutex> lk(mu_);
                if (cv_.wait_for(lk, interval, [this]() { return stopRequested_; })) {
                    break;
                }
            }
            (void)runOnce();
        }
    });
}

void LobbyMatchmakingCoordinator::stop() {
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) {
            return;
        }
        stopRequested_ = true;
        running_ = false;
        toJoin = std::move(worker_);
    }
    cv_.notify_all();
    if (toJoin.joinable()) {
        toJoin.join();
    }
}

bool LobbyMatchmakingCoordinator::isRunning() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return running_;
}

std::vector<MatchResult> LobbyMatchmakingCoordinator::runOnce() {
    if (!lobbyServer_ || !lobbyServer_->isRunning()) {
        return {};
    }

    auto matches = lobbyServer_->processMatchmaking();
    if (matches.empty()) {
        return matches;
    }

    for (const auto& match : matches) {
        std::string chosenNodeId;
        uint32_t allocatedInstanceId = 0;

        if (!gameNodes_.empty()) {
            const std::size_t count = gameNodes_.size();
            const std::size_t startIdx = nextNodeIdx_.fetch_add(1, std::memory_order_relaxed);
            for (std::size_t offset = 0; offset < count; ++offset) {
                const auto& node = gameNodes_[(startIdx + offset) % count];
                if (!node.client) {
                    continue;
                }
                if (!node.client->isConnected() && node.client->connect().is_err()) {
                    continue;
                }

                const uint32_t maxPlayers = std::max<uint32_t>(
                    config_.defaultMaxPlayers, static_cast<uint32_t>(match.players.size()));
                auto instRes = node.client->createInstance(config_.defaultMapId, maxPlayers);
                if (instRes.is_err()) {
                    continue;
                }

                allocatedInstanceId = instRes.value();
                chosenNodeId = node.nodeId;
                for (const auto& ticket : match.players) {
                    (void)node.client->addPlayer(cgs::foundation::PlayerId(ticket.playerId),
                                                 allocatedInstanceId);
                }
                break;
            }
        }

        ServerPushFrame frame;
        frame.opcode = LobbyOpcode::MatchReady;
        frame.assignGameNode = chosenNodeId;
        frame.assignInstanceId = allocatedInstanceId;
        frame.payload = encodeMatchReadyPayload(match.matchId, chosenNodeId, allocatedInstanceId);
        frame.targetUserIds.reserve(match.players.size());
        for (const auto& ticket : match.players) {
            frame.targetUserIds.push_back(ticket.playerId);
        }

        if (allocatedInstanceId != 0) {
            matchesPlaced_.fetch_add(1, std::memory_order_release);
            cgs::foundation::GameMetrics::instance().incrementCounter(
                "cgs_lobby_matches_placed_total");
        }

        bool pushed = false;
        if (gatewayPush_) {
            if (gatewayPush_->isConnected() || gatewayPush_->connect().is_ok()) {
                ServerPushBatch batch;
                batch.sourceNodeId = "lobby";
                batch.frames.push_back(frame);
                pushed = gatewayPush_->pushFrames(batch).is_ok();
            }
        }
        if (!pushed && lobbyGrpc_) {
            pushed = lobbyGrpc_->enqueuePushFrame(std::move(frame));
        }

        if (pushed && allocatedInstanceId == 0) {
            matchesPlaced_.fetch_add(1, std::memory_order_release);
            cgs::foundation::GameMetrics::instance().incrementCounter(
                "cgs_lobby_matches_placed_total");
        }
    }

    return matches;
}

uint64_t LobbyMatchmakingCoordinator::matchesPlaced() const noexcept {
    return matchesPlaced_.load(std::memory_order_acquire);
}

}  // namespace cgs::service
