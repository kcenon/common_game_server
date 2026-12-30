/// @file gateway_network_runtime.cpp
/// @brief GatewayNetworkRuntime binding GameNetworkManager to GatewayServer
///        and downstream Game/Lobby gRPC services.

#include "cgs/service/gateway_network_runtime.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/game_grpc.hpp"
#include "cgs/service/gateway_server.hpp"
#include "cgs/service/gateway_types.hpp"
#include "cgs/service/lobby_grpc.hpp"

#include <algorithm>
#include <unordered_set>

namespace cgs::service {

using cgs::foundation::errorCode;
using cgs::foundation::ErrorCode;
using cgs::foundation::GameMetrics;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;
using cgs::foundation::NetworkMessage;
using cgs::foundation::Protocol;
using cgs::foundation::SessionId;

namespace {

std::vector<uint8_t> encodeTransferNotice(const std::string& targetGameNode,
                                          uint32_t targetInstanceId) {
    std::string text = targetGameNode;
    if (targetInstanceId != 0) {
        text += ":" + std::to_string(targetInstanceId);
    }
    return std::vector<uint8_t>(text.begin(), text.end());
}

}  // namespace

GatewayNetworkRuntime::GatewayNetworkRuntime(std::shared_ptr<GatewayServer> gateway,
                                             GatewayNetworkConfig netConfig,
                                             std::shared_ptr<GameGrpcClient> gameClient,
                                             std::shared_ptr<LobbyGrpcClient> lobbyClient)
    : gateway_(std::move(gateway)),
      config_(std::move(netConfig)),
      gameClient_(std::move(gameClient)),
      lobbyClient_(std::move(lobbyClient)) {
    if (gameClient_) {
        router_.registerNode("game-0", gameClient_);
    }
}

GatewayNetworkRuntime::~GatewayNetworkRuntime() {
    stop();
}

void GatewayNetworkRuntime::registerGameNode(std::string nodeId,
                                             std::shared_ptr<GameGrpcClient> client,
                                             bool healthy) {
    router_.registerNode(std::move(nodeId), std::move(client), healthy);
}

void GatewayNetworkRuntime::unregisterGameNode(const std::string& nodeId) {
    router_.unregisterNode(nodeId);
}

GameNodeRouter& GatewayNetworkRuntime::gameNodeRouter() noexcept {
    return router_;
}

const GameNodeRouter& GatewayNetworkRuntime::gameNodeRouter() const noexcept {
    return router_;
}

GameResult<void> GatewayNetworkRuntime::start() {
    if (!gateway_) {
        return GameResult<void>::err(
            makeError(ErrorCode::InvalidArgument, "GatewayNetworkRuntime requires GatewayServer"));
    }
    if (running_.load(std::memory_order_acquire)) {
        return GameResult<void>::err(
            makeError(ErrorCode::GatewayAlreadyStarted, "gateway network runtime already running"));
    }

    network_.setMaxPendingOutboundMessages(config_.maxPendingOutboundMessages);

    if (!callbacksWired_) {
        network_.onConnected.connect([this](SessionId sid) {
            std::string remote = "session-" + std::to_string(sid.value());
            if (auto info = network_.sessionInfo(sid);
                info.has_value() && !info->remoteAddress.empty()) {
                remote = info->remoteAddress;
            }
            auto res = gateway_->handleConnect(sid, std::move(remote));
            if (res.is_err()) {
                network_.close(sid);
            }
        });

        network_.onDisconnected.connect([this](SessionId sid) { gateway_->handleDisconnect(sid); });

        network_.onError.connect([](SessionId /*sid*/, ErrorCode ec) {
            if (ec == ErrorCode::BackpressureSaturated) {
                GameMetrics::instance().incrementCounter(
                    "cgs_gateway_push_backpressure_drops_total");
            }
        });

        network_.setDefaultHandler([this](SessionId sid, const NetworkMessage& msg) {
            auto actionRes = gateway_->handleMessage(sid, msg.opcode, msg.payload);
            if (actionRes.is_err()) {
                return;
            }

            const auto& action = actionRes.value();
            if (action.type == GatewayActionType::Reply) {
                NetworkMessage reply;
                reply.opcode = action.replyOpcode;
                reply.payload = action.replyPayload;
                (void)network_.send(sid, reply);
                return;
            }

            if (action.type == GatewayActionType::Forward) {
                auto sess = gateway_->getSession(sid);
                const uint64_t userId = sess.has_value() ? sess->userId : 0;

                GameResult<ForwardedFrameReply> fwdRes = GameResult<ForwardedFrameReply>::err(
                    makeError(ErrorCode::RouteNotFound,
                              "no gRPC client registered for service: " + action.targetService));

                if (action.targetService == "game") {
                    std::string targetNode =
                        sess.has_value() ? sess->assignedGameNode : std::string{};
                    std::shared_ptr<GameGrpcClient> targetClient;

                    if (!targetNode.empty()) {
                        if (router_.isNodeHealthy(targetNode)) {
                            targetClient = router_.clientForNode(targetNode);
                        } else if (config_.allowNodeFailover) {
                            if (auto nextNode = router_.selectNodeExcluding(userId, targetNode);
                                nextNode.has_value()) {
                                targetNode = *nextNode;
                                targetClient = router_.clientForNode(targetNode);
                                (void)gateway_->assignGameNode(sid, targetNode);
                                GameMetrics::instance().incrementCounter(
                                    "cgs_gateway_node_failovers_total");
                            }
                        } else {
                            fwdRes = GameResult<ForwardedFrameReply>::err(makeError(
                                ErrorCode::RpcUnavailable,
                                "pinned game node unhealthy and failover disabled: " + targetNode));
                        }
                    } else if (auto selected = router_.selectNode(userId); selected.has_value()) {
                        targetNode = *selected;
                        targetClient = router_.clientForNode(targetNode);
                        (void)gateway_->assignGameNode(sid, targetNode);
                    }

                    if (targetClient) {
                        fwdRes = targetClient->forwardClientFrame(
                            sid.value(), userId, msg.opcode, msg.payload);
                        if (fwdRes.is_err() &&
                            errorCode(fwdRes.error()) == ErrorCode::RpcUnavailable) {
                            auto hc = targetClient->checkHealth();
                            if (!targetClient->isConnected() || hc.is_err() || !hc.value()) {
                                router_.setNodeHealthy(targetNode, false);
                                if (config_.allowNodeFailover) {
                                    if (auto nextNode =
                                            router_.selectNodeExcluding(userId, targetNode);
                                        nextNode.has_value()) {
                                        if (auto nextClient = router_.clientForNode(*nextNode)) {
                                            (void)gateway_->assignGameNode(sid, *nextNode);
                                            GameMetrics::instance().incrementCounter(
                                                "cgs_gateway_node_failovers_total");
                                            fwdRes = nextClient->forwardClientFrame(
                                                sid.value(), userId, msg.opcode, msg.payload);
                                        }
                                    }
                                }
                            }
                        }
                    }
                } else if (action.targetService == "lobby" && lobbyClient_) {
                    fwdRes = lobbyClient_->forwardClientFrame(
                        sid.value(), userId, msg.opcode, msg.payload);
                }

                if (fwdRes.is_ok()) {
                    forwardedFrames_.fetch_add(1, std::memory_order_relaxed);
                    GameMetrics::instance().incrementCounter("cgs_gateway_forwarded_frames_total");
                    if (fwdRes.value().hasReply) {
                        NetworkMessage reply;
                        reply.opcode = fwdRes.value().replyOpcode;
                        reply.payload = std::move(fwdRes.value().replyPayload);
                        (void)network_.send(sid, reply);
                    }
                }
            }
        });

        callbacksWired_ = true;
    }

    if (config_.enableTcp) {
        auto res = config_.useTcpTls ? network_.listen(config_.tcpPort, Protocol::TCP, config_.tls)
                                     : network_.listen(config_.tcpPort, Protocol::TCP);
        if (res.is_err()) {
            network_.stopAll();
            return res;
        }
    }

    if (config_.enableWebSocket) {
        auto res = network_.listen(config_.webSocketPort, Protocol::WebSocket);
        if (res.is_err()) {
            network_.stopAll();
            return res;
        }
    }

    if (config_.enableQuic) {
        auto res = network_.listen(config_.quicPort, Protocol::QUIC, config_.tls);
        if (res.is_err()) {
            network_.stopAll();
            return res;
        }
    }

    if (config_.enableDtls) {
        auto res = network_.listen(config_.dtlsPort, Protocol::DTLS, config_.tls);
        if (res.is_err()) {
            network_.stopAll();
            return res;
        }
    }

    if (config_.enablePushServer) {
        ServiceRpcServerConfig pushCfg;
        pushCfg.serviceName = std::string(GatewayPushServer::kServiceName);
        pushCfg.bindAddress =
            config_.pushBindAddress.empty() ? "127.0.0.1" : config_.pushBindAddress;
        pushCfg.port = config_.pushPort;
        pushCfg.tls = config_.pushRpcTls;
        if (pushCfg.tls.certPath.empty() && pushCfg.tls.keyPath.empty()) {
            pushCfg.tls.autoGenerateSelfSigned = true;
        }
        auto server = std::make_unique<GatewayPushServer>(
            [this](const RpcCallContext&, const ServerPushBatch& batch) -> GameResult<uint64_t> {
                return GameResult<uint64_t>::ok(deliverPushBatch(batch));
            },
            std::move(pushCfg));
        auto pushStart = server->start();
        if (pushStart.is_err()) {
            network_.stopAll();
            return pushStart;
        }
        pushServer_ = std::move(server);
    }

    running_.store(true, std::memory_order_release);

    if (config_.enablePushStreaming) {
        std::lock_guard<std::mutex> lock(pushMu_);
        pushStop_ = false;
        const auto pollWait = std::max(std::chrono::milliseconds(1), config_.pushPollInterval);
        pushThread_ = std::thread([this, pollWait]() {
            while (true) {
                {
                    std::unique_lock<std::mutex> lk(pushMu_);
                    if (pushStop_) {
                        break;
                    }
                }
                pollPushStreamsOnce();
                std::unique_lock<std::mutex> lk(pushMu_);
                if (pushCv_.wait_for(lk, pollWait, [this] { return pushStop_; })) {
                    break;
                }
            }
        });
    }

    if (config_.enableMaintenanceTimer) {
        std::lock_guard<std::mutex> lock(maintMu_);
        maintStop_ = false;
        const auto interval = std::max(std::chrono::milliseconds(20), config_.maintenanceInterval);
        maintThread_ = std::thread([this, interval]() {
            auto lastHeartbeat = std::chrono::steady_clock::now();
            while (true) {
                std::unique_lock<std::mutex> lk(maintMu_);
                if (maintCv_.wait_for(lk, interval, [this] { return maintStop_; })) {
                    break;
                }
                lk.unlock();

                bool sendHeartbeat = false;
                if (config_.heartbeatInterval.count() > 0) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now - lastHeartbeat >= config_.heartbeatInterval) {
                        sendHeartbeat = true;
                        lastHeartbeat = now;
                    }
                }
                runMaintenanceCycle(sendHeartbeat);
            }
        });
    }

    return GameResult<void>::ok(std::monostate{});
}

void GatewayNetworkRuntime::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(maintMu_);
        maintStop_ = true;
    }
    maintCv_.notify_all();
    if (maintThread_.joinable()) {
        maintThread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(pushMu_);
        pushStop_ = true;
    }
    pushCv_.notify_all();
    if (pushThread_.joinable()) {
        pushThread_.join();
    }
    if (pushServer_) {
        pushServer_->stop();
        pushServer_.reset();
    }
    network_.stopAll();
}

bool GatewayNetworkRuntime::isRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
}

uint16_t GatewayNetworkRuntime::boundPort(Protocol protocol) const {
    return network_.boundPort(protocol);
}

uint16_t GatewayNetworkRuntime::boundPushRpcPort() const noexcept {
    return pushServer_ ? pushServer_->boundPort() : 0;
}

GameResult<void> GatewayNetworkRuntime::initiateClientTransfer(SessionId sessionId,
                                                               const std::string& targetGameNode,
                                                               uint32_t targetInstanceId) {
    if (!gateway_) {
        return GameResult<void>::err(
            makeError(ErrorCode::InvalidArgument, "GatewayNetworkRuntime requires GatewayServer"));
    }
    auto res = gateway_->initiateGameNodeTransfer(sessionId, targetGameNode, targetInstanceId);
    if (res.is_err()) {
        return res;
    }

    NetworkMessage notice;
    notice.opcode = GatewayOpcode::ServerTransfer;
    notice.payload = encodeTransferNotice(targetGameNode, targetInstanceId);
    auto sendRes = network_.send(sessionId, notice);
    if (sendRes.is_err()) {
        return sendRes;
    }

    GameMetrics::instance().incrementCounter("cgs_gateway_server_transfers_total");
    return GameResult<void>::ok(std::monostate{});
}

uint64_t GatewayNetworkRuntime::deliverPushBatch(const ServerPushBatch& batch) {
    if (!gateway_ || !running_.load(std::memory_order_acquire)) {
        return 0;
    }

    uint64_t delivered = 0;
    for (const auto& frame : batch.frames) {
        cgs::foundation::TraceSpan span;
        if (!frame.traceparent.empty()) {
            span =
                GameMetrics::instance().startSpanFromTraceparent(frame.traceparent, "gateway.push");
            GameMetrics::instance().incrementCounter("cgs_gateway_push_traced_frames_total");
        }
        struct SpanFinisher {
            cgs::foundation::TraceSpan& ref;
            ~SpanFinisher() {
                if (!ref.traceId.empty()) {
                    GameMetrics::instance().endSpan(ref);
                }
            }
        } spanGuard{span};

        std::vector<SessionId> targets;
        targets.reserve(frame.targetSessionIds.size() + frame.targetUserIds.size());
        std::unordered_set<uint64_t> seen;

        for (uint64_t rawSid : frame.targetSessionIds) {
            if (seen.insert(rawSid).second) {
                targets.emplace_back(rawSid);
            }
        }
        for (uint64_t uid : frame.targetUserIds) {
            if (auto sess = gateway_->findSessionByUserId(uid);
                sess.has_value() && seen.insert(sess->sessionId.value()).second) {
                targets.push_back(sess->sessionId);
            }
        }

        for (SessionId sid : targets) {
            if (frame.initiateTransfer && !frame.assignGameNode.empty()) {
                (void)initiateClientTransfer(sid, frame.assignGameNode, frame.assignInstanceId);
            } else if (!frame.assignGameNode.empty()) {
                (void)gateway_->assignGameNode(sid, frame.assignGameNode, frame.assignInstanceId);
            }

            if (frame.opcode != 0) {
                const auto maxPending = network_.maxPendingOutboundMessages();
                if (maxPending > 0 && network_.pendingOutboundCount(sid) >= maxPending) {
                    GameMetrics::instance().incrementCounter(
                        "cgs_gateway_push_backpressure_drops_total");
                    continue;
                }
                NetworkMessage msg;
                msg.opcode = frame.opcode;
                msg.payload = frame.payload;
                auto sendRes = network_.send(sid, msg);
                if (sendRes.is_ok()) {
                    ++delivered;
                    pushedFrames_.fetch_add(1, std::memory_order_relaxed);
                    GameMetrics::instance().incrementCounter("cgs_gateway_pushed_frames_total");
                }
            }

            if (frame.disconnectAfter) {
                network_.close(sid);
                gateway_->handleDisconnect(sid);
            }
        }
    }
    return delivered;
}

void GatewayNetworkRuntime::pollPushStreamsOnce() {
    auto gameClients = router_.allClients();
    for (const auto& [nodeId, client] : gameClients) {
        if (!running_.load(std::memory_order_acquire)) {
            return;
        }
        if (!client || !client->isConnected()) {
            continue;
        }
        auto framesRes = client->pullPushStream(64, std::chrono::milliseconds(0));
        if (framesRes.is_ok() && !framesRes.value().empty()) {
            ServerPushBatch batch;
            batch.sourceNodeId = nodeId;
            batch.frames = std::move(framesRes).value();
            (void)deliverPushBatch(batch);
        }
    }

    if (running_.load(std::memory_order_acquire) && lobbyClient_ && lobbyClient_->isConnected()) {
        auto framesRes = lobbyClient_->pullPushStream(64, std::chrono::milliseconds(0));
        if (framesRes.is_ok() && !framesRes.value().empty()) {
            ServerPushBatch batch;
            batch.sourceNodeId = "lobby";
            batch.frames = std::move(framesRes).value();
            (void)deliverPushBatch(batch);
        }
    }
}

void GatewayNetworkRuntime::runMaintenanceCycle(bool emitHeartbeats) {
    if (!gateway_ || !running_.load(std::memory_order_acquire)) {
        return;
    }

    const auto expiredAuth = gateway_->cleanupExpiredAuth();
    for (SessionId sid : expiredAuth) {
        network_.close(sid);
        GameMetrics::instance().incrementCounter("cgs_gateway_evicted_sessions_total");
    }

    const auto idleSessions = gateway_->cleanupIdleSessions();
    for (SessionId sid : idleSessions) {
        network_.close(sid);
        GameMetrics::instance().incrementCounter("cgs_gateway_evicted_sessions_total");
    }

    if (emitHeartbeats && running_.load(std::memory_order_acquire)) {
        NetworkMessage ping;
        ping.opcode = GatewayOpcode::Ping;
        for (SessionId sid : gateway_->authenticatedSessionIds()) {
            (void)network_.send(sid, ping);
        }
    }
}

cgs::foundation::GameNetworkManager& GatewayNetworkRuntime::networkManager() noexcept {
    return network_;
}

uint64_t GatewayNetworkRuntime::forwardedFrames() const noexcept {
    return forwardedFrames_.load(std::memory_order_relaxed);
}

uint64_t GatewayNetworkRuntime::pushedFrames() const noexcept {
    return pushedFrames_.load(std::memory_order_relaxed);
}

}  // namespace cgs::service
