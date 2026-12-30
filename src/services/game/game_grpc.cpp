/// @file game_grpc.cpp
/// @brief gRPC server and client implementation for cgs.game.v1.GameService.

#include "cgs/service/game_grpc.hpp"

#include "cgs/foundation/error_code.hpp"

namespace cgs::service {

namespace {

using cgs::ecs::Entity;
using cgs::foundation::ErrorCode;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;
using cgs::foundation::PlayerId;

constexpr const char* kMethodCreateInstance = "/cgs.game.v1.GameService/CreateInstance";
constexpr const char* kMethodDestroyInstance = "/cgs.game.v1.GameService/DestroyInstance";
constexpr const char* kMethodAddPlayer = "/cgs.game.v1.GameService/AddPlayer";
constexpr const char* kMethodRemovePlayer = "/cgs.game.v1.GameService/RemovePlayer";
constexpr const char* kMethodTransferPlayer = "/cgs.game.v1.GameService/TransferPlayer";
constexpr const char* kMethodGetStats = "/cgs.game.v1.GameService/GetStats";
constexpr const char* kMethodForwardClientFrame = "/cgs.game.v1.GameService/ForwardClientFrame";
constexpr const char* kMethodStreamPushFrames = "/cgs.game.v1.GameService/StreamPushFrames";

constexpr uint16_t kGameCommandOpcode = 0x0101;
constexpr uint16_t kGameAckOpcode = 0x0102;

}  // namespace

// ── GameGrpcServer ──────────────────────────────────────────────────────────

GameGrpcServer::GameGrpcServer(std::shared_ptr<GameServer> gameServer,
                               ServiceRpcServerConfig rpcConfig)
    : gameServer_(std::move(gameServer)), rpcServer_([&] {
          if (rpcConfig.serviceName.empty() || rpcConfig.serviceName == "cgs.service") {
              rpcConfig.serviceName = std::string(kServiceName);
          }
          return std::move(rpcConfig);
      }()) {
    rpcServer_.registerUnary(
        kMethodCreateInstance,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!gameServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "game server unavailable"));
            }
            const auto mapId = rpc_codec::getU32(req, "map_id");
            const auto maxPlayers = rpc_codec::getU32(req, "max_players", 100);
            auto res = gameServer_->createInstance(mapId, maxPlayers);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            kcenon::container::value_container resp;
            rpc_codec::setU32(resp, "instance_id", res.value());
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    rpcServer_.registerUnary(
        kMethodDestroyInstance,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!gameServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "game server unavailable"));
            }
            const auto instanceId = rpc_codec::getU32(req, "instance_id");
            auto res = gameServer_->destroyInstance(instanceId);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            return GameResult<kcenon::container::value_container>::ok(
                kcenon::container::value_container{});
        });

    rpcServer_.registerUnary(
        kMethodAddPlayer,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!gameServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "game server unavailable"));
            }
            const PlayerId playerId(rpc_codec::getU64(req, "player_id"));
            const auto instanceId = rpc_codec::getU32(req, "instance_id");
            auto res = gameServer_->addPlayer(playerId, instanceId);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            kcenon::container::value_container resp;
            rpc_codec::setU32(resp, "entity_id", res.value().id());
            rpc_codec::setU32(resp, "entity_version", res.value().version());
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    rpcServer_.registerUnary(
        kMethodRemovePlayer,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!gameServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "game server unavailable"));
            }
            const PlayerId playerId(rpc_codec::getU64(req, "player_id"));
            auto res = gameServer_->removePlayer(playerId);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            return GameResult<kcenon::container::value_container>::ok(
                kcenon::container::value_container{});
        });

    rpcServer_.registerUnary(
        kMethodTransferPlayer,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!gameServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "game server unavailable"));
            }
            const PlayerId playerId(rpc_codec::getU64(req, "player_id"));
            const auto targetInstanceId = rpc_codec::getU32(req, "target_instance_id");
            auto res = gameServer_->transferPlayer(playerId, targetInstanceId);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            return GameResult<kcenon::container::value_container>::ok(
                kcenon::container::value_container{});
        });

    rpcServer_.registerUnary(
        kMethodGetStats,
        [this](const RpcCallContext&, const kcenon::container::value_container&)
            -> GameResult<kcenon::container::value_container> {
            if (!gameServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "game server unavailable"));
            }
            const auto st = gameServer_->stats();
            kcenon::container::value_container resp;
            rpc_codec::setU64(resp, "total_ticks", st.totalTicks);
            rpc_codec::setDouble(resp, "last_update_ms", static_cast<double>(st.lastUpdateTimeMs));
            rpc_codec::setDouble(
                resp, "last_budget_util", static_cast<double>(st.lastBudgetUtilization));
            rpc_codec::setU64(resp, "entity_count", static_cast<uint64_t>(st.entityCount));
            rpc_codec::setU64(resp, "player_count", static_cast<uint64_t>(st.playerCount));
            rpc_codec::setU32(resp, "active_instances", st.activeInstances);
            rpc_codec::setU32(resp, "draining_instances", st.drainingInstances);
            rpc_codec::setU64(resp, "players_joined", st.playersJoined);
            rpc_codec::setU64(resp, "players_left", st.playersLeft);
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    rpcServer_.registerUnary(
        kMethodForwardClientFrame,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!gameServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "game server unavailable"));
            }
            forwardedFrameCount_.fetch_add(1, std::memory_order_relaxed);
            const auto sessionId = rpc_codec::getU64(req, "session_id");
            const auto userId = rpc_codec::getU64(req, "user_id");
            const auto opcode = rpc_codec::getU16(req, "opcode");
            const auto payload = rpc_codec::getBytes(req, "payload");

            ClientFrameHandler custom;
            {
                std::lock_guard<std::mutex> lock(frameHandlerMu_);
                custom = frameHandler_;
            }

            ForwardedFrameReply reply;
            if (custom) {
                auto res = custom(sessionId, userId, opcode, payload);
                if (res.is_err()) {
                    return GameResult<kcenon::container::value_container>::err(res.error());
                }
                reply = std::move(res).value();
            } else if (opcode == kGameCommandOpcode) {
                reply.hasReply = true;
                reply.replyOpcode = kGameAckOpcode;
                if (!payload.empty()) {
                    reply.replyPayload = payload;
                } else {
                    const std::string ack = "game_ack";
                    reply.replyPayload.assign(ack.begin(), ack.end());
                }
            } else {
                reply.hasReply = true;
                reply.replyOpcode = static_cast<uint16_t>(opcode + 1);
                reply.replyPayload = payload;
            }

            kcenon::container::value_container resp;
            rpc_codec::setBool(resp, "has_reply", reply.hasReply);
            rpc_codec::setU16(resp, "reply_opcode", reply.replyOpcode);
            rpc_codec::setBytes(resp, "reply_payload", reply.replyPayload);
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    registerPushStreamMethod(rpcServer_, kMethodStreamPushFrames, pushQueue_);
}

GameGrpcServer::~GameGrpcServer() {
    stop();
}

GameResult<void> GameGrpcServer::start() {
    pushQueue_.reset();
    return rpcServer_.start();
}

void GameGrpcServer::stop() {
    pushQueue_.stop();
    rpcServer_.stop();
}

bool GameGrpcServer::enqueuePushFrame(ServerPushFrame frame) {
    return pushQueue_.enqueue(std::move(frame));
}

std::size_t GameGrpcServer::enqueuePushBatch(const ServerPushBatch& batch) {
    return pushQueue_.enqueueBatch(batch);
}

std::size_t GameGrpcServer::pendingPushCount() const {
    return pushQueue_.pendingCount();
}

uint64_t GameGrpcServer::droppedPushCount() const noexcept {
    return pushQueue_.droppedCount();
}

void GameGrpcServer::setClientFrameHandler(ClientFrameHandler handler) {
    std::lock_guard<std::mutex> lock(frameHandlerMu_);
    frameHandler_ = std::move(handler);
}

bool GameGrpcServer::isRunning() const noexcept {
    return rpcServer_.isRunning();
}

uint16_t GameGrpcServer::boundPort() const noexcept {
    return rpcServer_.boundPort();
}

const std::string& GameGrpcServer::activeCertPath() const noexcept {
    return rpcServer_.activeCertPath();
}

void GameGrpcServer::setServing(bool serving) {
    rpcServer_.setServing(serving);
}

uint64_t GameGrpcServer::requestCount() const noexcept {
    return rpcServer_.requestCount();
}

uint64_t GameGrpcServer::tracedRequestCount() const noexcept {
    return rpcServer_.tracedRequestCount();
}

uint64_t GameGrpcServer::forwardedFrameCount() const noexcept {
    return forwardedFrameCount_.load(std::memory_order_relaxed);
}

// ── GameGrpcClient ──────────────────────────────────────────────────────────

GameGrpcClient::GameGrpcClient(ServiceRpcClientConfig rpcConfig)
    : rpcClient_(std::move(rpcConfig)) {}

GameGrpcClient::~GameGrpcClient() {
    disconnect();
}

GameResult<void> GameGrpcClient::connect() {
    return rpcClient_.connect();
}

void GameGrpcClient::disconnect() {
    rpcClient_.disconnect();
}

bool GameGrpcClient::isConnected() const noexcept {
    return rpcClient_.isConnected();
}

GameResult<bool> GameGrpcClient::checkHealth() const {
    return rpcClient_.checkHealth(GameGrpcServer::kServiceName);
}

GameResult<uint32_t> GameGrpcClient::createInstance(uint32_t mapId, uint32_t maxPlayers) {
    kcenon::container::value_container req;
    rpc_codec::setU32(req, "map_id", mapId);
    rpc_codec::setU32(req, "max_players", maxPlayers);

    auto res = rpcClient_.callUnary(kMethodCreateInstance, req);
    if (res.is_err()) {
        return GameResult<uint32_t>::err(res.error());
    }
    return GameResult<uint32_t>::ok(rpc_codec::getU32(res.value(), "instance_id"));
}

GameResult<void> GameGrpcClient::destroyInstance(uint32_t instanceId) {
    kcenon::container::value_container req;
    rpc_codec::setU32(req, "instance_id", instanceId);

    auto res = rpcClient_.callUnary(kMethodDestroyInstance, req);
    if (res.is_err()) {
        return GameResult<void>::err(res.error());
    }
    return GameResult<void>::ok(std::monostate{});
}

GameResult<Entity> GameGrpcClient::addPlayer(PlayerId playerId, uint32_t instanceId) {
    kcenon::container::value_container req;
    rpc_codec::setU64(req, "player_id", playerId.value());
    rpc_codec::setU32(req, "instance_id", instanceId);

    auto res = rpcClient_.callUnary(kMethodAddPlayer, req);
    if (res.is_err()) {
        return GameResult<Entity>::err(res.error());
    }
    const auto id = rpc_codec::getU32(res.value(), "entity_id");
    const auto ver = static_cast<uint8_t>(rpc_codec::getU32(res.value(), "entity_version"));
    return GameResult<Entity>::ok(Entity(id, ver));
}

GameResult<void> GameGrpcClient::removePlayer(PlayerId playerId) {
    kcenon::container::value_container req;
    rpc_codec::setU64(req, "player_id", playerId.value());

    auto res = rpcClient_.callUnary(kMethodRemovePlayer, req);
    if (res.is_err()) {
        return GameResult<void>::err(res.error());
    }
    return GameResult<void>::ok(std::monostate{});
}

GameResult<void> GameGrpcClient::transferPlayer(PlayerId playerId, uint32_t targetInstanceId) {
    kcenon::container::value_container req;
    rpc_codec::setU64(req, "player_id", playerId.value());
    rpc_codec::setU32(req, "target_instance_id", targetInstanceId);

    auto res = rpcClient_.callUnary(kMethodTransferPlayer, req);
    if (res.is_err()) {
        return GameResult<void>::err(res.error());
    }
    return GameResult<void>::ok(std::monostate{});
}

GameResult<GameServerStats> GameGrpcClient::getStats() {
    kcenon::container::value_container req;
    auto res = rpcClient_.callUnary(kMethodGetStats, req);
    if (res.is_err()) {
        return GameResult<GameServerStats>::err(res.error());
    }

    const auto& vc = res.value();
    GameServerStats st;
    st.totalTicks = rpc_codec::getU64(vc, "total_ticks");
    st.lastUpdateTimeMs = static_cast<float>(rpc_codec::getDouble(vc, "last_update_ms"));
    st.lastBudgetUtilization = static_cast<float>(rpc_codec::getDouble(vc, "last_budget_util"));
    st.entityCount = static_cast<std::size_t>(rpc_codec::getU64(vc, "entity_count"));
    st.playerCount = static_cast<std::size_t>(rpc_codec::getU64(vc, "player_count"));
    st.activeInstances = rpc_codec::getU32(vc, "active_instances");
    st.drainingInstances = rpc_codec::getU32(vc, "draining_instances");
    st.playersJoined = rpc_codec::getU64(vc, "players_joined");
    st.playersLeft = rpc_codec::getU64(vc, "players_left");
    return GameResult<GameServerStats>::ok(st);
}

GameResult<ForwardedFrameReply> GameGrpcClient::forwardClientFrame(
    uint64_t sessionId, uint64_t userId, uint16_t opcode, const std::vector<uint8_t>& payload) {
    kcenon::container::value_container req;
    rpc_codec::setU64(req, "session_id", sessionId);
    rpc_codec::setU64(req, "user_id", userId);
    rpc_codec::setU16(req, "opcode", opcode);
    rpc_codec::setBytes(req, "payload", payload);

    auto res = rpcClient_.callUnary(kMethodForwardClientFrame, req);
    if (res.is_err()) {
        return GameResult<ForwardedFrameReply>::err(res.error());
    }

    const auto& vc = res.value();
    ForwardedFrameReply reply;
    reply.hasReply = rpc_codec::getBool(vc, "has_reply");
    reply.replyOpcode = rpc_codec::getU16(vc, "reply_opcode");
    reply.replyPayload = rpc_codec::getBytes(vc, "reply_payload");
    return GameResult<ForwardedFrameReply>::ok(std::move(reply));
}

GameResult<std::vector<ServerPushFrame>> GameGrpcClient::pullPushStream(
    uint32_t maxFrames, std::chrono::milliseconds waitTimeout) {
    return pullPushStreamMethod(rpcClient_, kMethodStreamPushFrames, maxFrames, waitTimeout);
}

}  // namespace cgs::service
