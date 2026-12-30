/// @file lobby_grpc.cpp
/// @brief gRPC server and client implementation for cgs.lobby.v1.LobbyService.

#include "cgs/service/lobby_grpc.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/service/lobby_server.hpp"

namespace cgs::service {

namespace {

using cgs::foundation::ErrorCode;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;

constexpr const char* kMethodEnqueuePlayer = "/cgs.lobby.v1.LobbyService/EnqueuePlayer";
constexpr const char* kMethodDequeuePlayer = "/cgs.lobby.v1.LobbyService/DequeuePlayer";
constexpr const char* kMethodCreateParty = "/cgs.lobby.v1.LobbyService/CreateParty";
constexpr const char* kMethodAddPartyMember = "/cgs.lobby.v1.LobbyService/AddPartyMember";
constexpr const char* kMethodEnqueueParty = "/cgs.lobby.v1.LobbyService/EnqueueParty";
constexpr const char* kMethodProcessMatchmaking = "/cgs.lobby.v1.LobbyService/ProcessMatchmaking";
constexpr const char* kMethodGetStats = "/cgs.lobby.v1.LobbyService/GetStats";
constexpr const char* kMethodForwardClientFrame = "/cgs.lobby.v1.LobbyService/ForwardClientFrame";
constexpr const char* kMethodStreamPushFrames = "/cgs.lobby.v1.LobbyService/StreamPushFrames";

constexpr uint16_t kLobbyQueueRequestOpcode = 0x0201;
constexpr uint16_t kLobbyQueueAckOpcode = 0x0202;

void encodeRating(kcenon::container::value_container& vc,
                  const std::string& prefix,
                  const PlayerRating& rating) {
    rpc_codec::setI64(vc, prefix + "mmr", rating.mmr);
    rpc_codec::setDouble(vc, prefix + "uncertainty", static_cast<double>(rating.uncertainty));
    rpc_codec::setU32(vc, prefix + "games_played", rating.gamesPlayed);
}

PlayerRating decodeRating(const kcenon::container::value_container& vc, const std::string& prefix) {
    PlayerRating r;
    r.mmr = static_cast<int32_t>(rpc_codec::getI64(vc, prefix + "mmr", 1500));
    r.uncertainty = static_cast<float>(rpc_codec::getDouble(vc, prefix + "uncertainty", 350.0));
    r.gamesPlayed = rpc_codec::getU32(vc, prefix + "games_played", 0);
    return r;
}

}  // namespace

// ── LobbyGrpcServer ─────────────────────────────────────────────────────────

LobbyGrpcServer::LobbyGrpcServer(std::shared_ptr<LobbyServer> lobbyServer,
                                 ServiceRpcServerConfig rpcConfig)
    : lobbyServer_(std::move(lobbyServer)), rpcServer_([&] {
          if (rpcConfig.serviceName.empty() || rpcConfig.serviceName == "cgs.service") {
              rpcConfig.serviceName = std::string(kServiceName);
          }
          return std::move(rpcConfig);
      }()) {
    rpcServer_.registerUnary(
        kMethodEnqueuePlayer,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!lobbyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "lobby server unavailable"));
            }
            const auto playerId = rpc_codec::getU64(req, "player_id");
            const auto rating = decodeRating(req, "");
            const auto mode = static_cast<GameMode>(rpc_codec::getU32(req, "mode"));
            const auto region = static_cast<Region>(rpc_codec::getU32(req, "region"));

            auto res = lobbyServer_->enqueuePlayer(playerId, rating, mode, region);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            return GameResult<kcenon::container::value_container>::ok(
                kcenon::container::value_container{});
        });

    rpcServer_.registerUnary(
        kMethodDequeuePlayer,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!lobbyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "lobby server unavailable"));
            }
            const auto playerId = rpc_codec::getU64(req, "player_id");
            kcenon::container::value_container resp;
            rpc_codec::setBool(resp, "dequeued", lobbyServer_->dequeuePlayer(playerId));
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    rpcServer_.registerUnary(
        kMethodCreateParty,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!lobbyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "lobby server unavailable"));
            }
            const auto leaderId = rpc_codec::getU64(req, "leader_id");
            const auto leaderName = rpc_codec::getString(req, "leader_name");
            const auto rating = decodeRating(req, "");

            auto res = lobbyServer_->createParty(leaderId, leaderName, rating);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            kcenon::container::value_container resp;
            rpc_codec::setU64(resp, "party_id", res.value());
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    rpcServer_.registerUnary(
        kMethodAddPartyMember,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!lobbyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "lobby server unavailable"));
            }
            const auto partyId = rpc_codec::getU64(req, "party_id");
            const auto playerId = rpc_codec::getU64(req, "player_id");
            const auto name = rpc_codec::getString(req, "name");
            const auto rating = decodeRating(req, "");

            auto res = lobbyServer_->addPartyMember(partyId, playerId, name, rating);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            return GameResult<kcenon::container::value_container>::ok(
                kcenon::container::value_container{});
        });

    rpcServer_.registerUnary(
        kMethodEnqueueParty,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!lobbyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "lobby server unavailable"));
            }
            const auto partyId = rpc_codec::getU64(req, "party_id");
            auto res = lobbyServer_->enqueueParty(partyId);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            return GameResult<kcenon::container::value_container>::ok(
                kcenon::container::value_container{});
        });

    rpcServer_.registerUnary(
        kMethodProcessMatchmaking,
        [this](const RpcCallContext&, const kcenon::container::value_container&)
            -> GameResult<kcenon::container::value_container> {
            if (!lobbyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "lobby server unavailable"));
            }
            auto matches = lobbyServer_->processMatchmaking();
            kcenon::container::value_container resp;
            rpc_codec::setU32(resp, "match_count", static_cast<uint32_t>(matches.size()));
            for (std::size_t i = 0; i < matches.size(); ++i) {
                const auto mp = "m." + std::to_string(i) + ".";
                const auto& m = matches[i];
                rpc_codec::setU64(resp, mp + "id", m.matchId);
                rpc_codec::setDouble(resp, mp + "avg", static_cast<double>(m.averageRating));
                rpc_codec::setDouble(resp, mp + "qual", static_cast<double>(m.matchQuality));
                rpc_codec::setU32(resp, mp + "pcnt", static_cast<uint32_t>(m.players.size()));
                for (std::size_t j = 0; j < m.players.size(); ++j) {
                    const auto pp = mp + "p." + std::to_string(j) + ".";
                    const auto& t = m.players[j];
                    rpc_codec::setU64(resp, pp + "pid", t.playerId);
                    encodeRating(resp, pp, t.rating);
                    rpc_codec::setU32(resp, pp + "mode", static_cast<uint32_t>(t.mode));
                    rpc_codec::setU32(resp, pp + "reg", static_cast<uint32_t>(t.region));
                }
            }
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    rpcServer_.registerUnary(
        kMethodGetStats,
        [this](const RpcCallContext&, const kcenon::container::value_container&)
            -> GameResult<kcenon::container::value_container> {
            if (!lobbyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "lobby server unavailable"));
            }
            const auto st = lobbyServer_->stats();
            kcenon::container::value_container resp;
            rpc_codec::setU64(resp, "queued_players", static_cast<uint64_t>(st.queuedPlayers));
            rpc_codec::setU64(resp, "matches_formed", st.matchesFormed);
            rpc_codec::setU64(resp, "active_parties", static_cast<uint64_t>(st.activeParties));
            rpc_codec::setU64(resp, "parties_created", st.partiesCreated);
            rpc_codec::setU64(resp, "parties_disbanded", st.partiesDisbanded);
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    rpcServer_.registerUnary(
        kMethodForwardClientFrame,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!lobbyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "lobby server unavailable"));
            }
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
            } else if (opcode == kLobbyQueueRequestOpcode) {
                if (userId != 0 && !lobbyServer_->isPlayerQueued(userId)) {
                    auto enqRes = lobbyServer_->enqueuePlayer(userId, PlayerRating{});
                    if (enqRes.is_err() &&
                        cgs::foundation::errorCode(enqRes.error()) != ErrorCode::AlreadyInQueue) {
                        return GameResult<kcenon::container::value_container>::err(enqRes.error());
                    }
                }
                reply.hasReply = true;
                reply.replyOpcode = kLobbyQueueAckOpcode;
                if (!payload.empty()) {
                    reply.replyPayload = payload;
                } else {
                    const std::string ack = "lobby_queued";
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

LobbyGrpcServer::~LobbyGrpcServer() {
    stop();
}

GameResult<void> LobbyGrpcServer::start() {
    pushQueue_.reset();
    return rpcServer_.start();
}

void LobbyGrpcServer::stop() {
    pushQueue_.stop();
    rpcServer_.stop();
}

bool LobbyGrpcServer::enqueuePushFrame(ServerPushFrame frame) {
    return pushQueue_.enqueue(std::move(frame));
}

std::size_t LobbyGrpcServer::enqueuePushBatch(const ServerPushBatch& batch) {
    return pushQueue_.enqueueBatch(batch);
}

std::size_t LobbyGrpcServer::pendingPushCount() const {
    return pushQueue_.pendingCount();
}

uint64_t LobbyGrpcServer::droppedPushCount() const noexcept {
    return pushQueue_.droppedCount();
}

void LobbyGrpcServer::setClientFrameHandler(ClientFrameHandler handler) {
    std::lock_guard<std::mutex> lock(frameHandlerMu_);
    frameHandler_ = std::move(handler);
}

bool LobbyGrpcServer::isRunning() const noexcept {
    return rpcServer_.isRunning();
}

uint16_t LobbyGrpcServer::boundPort() const noexcept {
    return rpcServer_.boundPort();
}

const std::string& LobbyGrpcServer::activeCertPath() const noexcept {
    return rpcServer_.activeCertPath();
}

void LobbyGrpcServer::setServing(bool serving) {
    rpcServer_.setServing(serving);
}

uint64_t LobbyGrpcServer::requestCount() const noexcept {
    return rpcServer_.requestCount();
}

uint64_t LobbyGrpcServer::tracedRequestCount() const noexcept {
    return rpcServer_.tracedRequestCount();
}

// ── LobbyGrpcClient ─────────────────────────────────────────────────────────

LobbyGrpcClient::LobbyGrpcClient(ServiceRpcClientConfig rpcConfig)
    : rpcClient_(std::move(rpcConfig)) {}

LobbyGrpcClient::~LobbyGrpcClient() {
    disconnect();
}

GameResult<void> LobbyGrpcClient::connect() {
    return rpcClient_.connect();
}

void LobbyGrpcClient::disconnect() {
    rpcClient_.disconnect();
}

bool LobbyGrpcClient::isConnected() const noexcept {
    return rpcClient_.isConnected();
}

GameResult<bool> LobbyGrpcClient::checkHealth() const {
    return rpcClient_.checkHealth(LobbyGrpcServer::kServiceName);
}

GameResult<void> LobbyGrpcClient::enqueuePlayer(uint64_t playerId,
                                                PlayerRating rating,
                                                GameMode mode,
                                                Region region) {
    kcenon::container::value_container req;
    rpc_codec::setU64(req, "player_id", playerId);
    encodeRating(req, "", rating);
    rpc_codec::setU32(req, "mode", static_cast<uint32_t>(mode));
    rpc_codec::setU32(req, "region", static_cast<uint32_t>(region));

    auto res = rpcClient_.callUnary(kMethodEnqueuePlayer, req);
    if (res.is_err()) {
        return GameResult<void>::err(res.error());
    }
    return GameResult<void>::ok(std::monostate{});
}

GameResult<bool> LobbyGrpcClient::dequeuePlayer(uint64_t playerId) {
    kcenon::container::value_container req;
    rpc_codec::setU64(req, "player_id", playerId);

    auto res = rpcClient_.callUnary(kMethodDequeuePlayer, req);
    if (res.is_err()) {
        return GameResult<bool>::err(res.error());
    }
    return GameResult<bool>::ok(rpc_codec::getBool(res.value(), "dequeued"));
}

GameResult<PartyId> LobbyGrpcClient::createParty(uint64_t leaderId,
                                                 const std::string& leaderName,
                                                 PlayerRating leaderRating) {
    kcenon::container::value_container req;
    rpc_codec::setU64(req, "leader_id", leaderId);
    rpc_codec::setString(req, "leader_name", leaderName);
    encodeRating(req, "", leaderRating);

    auto res = rpcClient_.callUnary(kMethodCreateParty, req);
    if (res.is_err()) {
        return GameResult<PartyId>::err(res.error());
    }
    return GameResult<PartyId>::ok(rpc_codec::getU64(res.value(), "party_id"));
}

GameResult<void> LobbyGrpcClient::addPartyMember(PartyId partyId,
                                                 uint64_t playerId,
                                                 const std::string& name,
                                                 PlayerRating rating) {
    kcenon::container::value_container req;
    rpc_codec::setU64(req, "party_id", partyId);
    rpc_codec::setU64(req, "player_id", playerId);
    rpc_codec::setString(req, "name", name);
    encodeRating(req, "", rating);

    auto res = rpcClient_.callUnary(kMethodAddPartyMember, req);
    if (res.is_err()) {
        return GameResult<void>::err(res.error());
    }
    return GameResult<void>::ok(std::monostate{});
}

GameResult<void> LobbyGrpcClient::enqueueParty(PartyId partyId) {
    kcenon::container::value_container req;
    rpc_codec::setU64(req, "party_id", partyId);

    auto res = rpcClient_.callUnary(kMethodEnqueueParty, req);
    if (res.is_err()) {
        return GameResult<void>::err(res.error());
    }
    return GameResult<void>::ok(std::monostate{});
}

GameResult<std::vector<MatchResult>> LobbyGrpcClient::processMatchmaking() {
    kcenon::container::value_container req;
    auto res = rpcClient_.callUnary(kMethodProcessMatchmaking, req);
    if (res.is_err()) {
        return GameResult<std::vector<MatchResult>>::err(res.error());
    }

    const auto& vc = res.value();
    const auto count = rpc_codec::getU32(vc, "match_count");
    std::vector<MatchResult> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto mp = "m." + std::to_string(i) + ".";
        MatchResult m;
        m.matchId = rpc_codec::getU64(vc, mp + "id");
        m.averageRating = static_cast<float>(rpc_codec::getDouble(vc, mp + "avg"));
        m.matchQuality = static_cast<float>(rpc_codec::getDouble(vc, mp + "qual"));
        const auto pcnt = rpc_codec::getU32(vc, mp + "pcnt");
        m.players.reserve(pcnt);
        for (uint32_t j = 0; j < pcnt; ++j) {
            const auto pp = mp + "p." + std::to_string(j) + ".";
            MatchmakingTicket t;
            t.playerId = rpc_codec::getU64(vc, pp + "pid");
            t.rating = decodeRating(vc, pp);
            t.mode = static_cast<GameMode>(rpc_codec::getU32(vc, pp + "mode"));
            t.region = static_cast<Region>(rpc_codec::getU32(vc, pp + "reg"));
            m.players.push_back(std::move(t));
        }
        out.push_back(std::move(m));
    }
    return GameResult<std::vector<MatchResult>>::ok(std::move(out));
}

GameResult<LobbyStats> LobbyGrpcClient::getStats() {
    kcenon::container::value_container req;
    auto res = rpcClient_.callUnary(kMethodGetStats, req);
    if (res.is_err()) {
        return GameResult<LobbyStats>::err(res.error());
    }

    const auto& vc = res.value();
    LobbyStats st;
    st.queuedPlayers = static_cast<std::size_t>(rpc_codec::getU64(vc, "queued_players"));
    st.matchesFormed = rpc_codec::getU64(vc, "matches_formed");
    st.activeParties = static_cast<std::size_t>(rpc_codec::getU64(vc, "active_parties"));
    st.partiesCreated = rpc_codec::getU64(vc, "parties_created");
    st.partiesDisbanded = rpc_codec::getU64(vc, "parties_disbanded");
    return GameResult<LobbyStats>::ok(st);
}

GameResult<ForwardedFrameReply> LobbyGrpcClient::forwardClientFrame(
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

GameResult<std::vector<ServerPushFrame>> LobbyGrpcClient::pullPushStream(
    uint32_t maxFrames, std::chrono::milliseconds waitTimeout) {
    return pullPushStreamMethod(rpcClient_, kMethodStreamPushFrames, maxFrames, waitTimeout);
}

}  // namespace cgs::service
