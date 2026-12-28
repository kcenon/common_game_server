/// @file gateway_network_runtime.cpp
/// @brief GatewayNetworkRuntime binding GameNetworkManager to GatewayServer
///        and downstream Game/Lobby gRPC services.

#include "cgs/service/gateway_network_runtime.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/game_grpc.hpp"
#include "cgs/service/gateway_server.hpp"
#include "cgs/service/lobby_grpc.hpp"

namespace cgs::service {

using cgs::foundation::ErrorCode;
using cgs::foundation::GameMetrics;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;
using cgs::foundation::NetworkMessage;
using cgs::foundation::Protocol;
using cgs::foundation::SessionId;

GatewayNetworkRuntime::GatewayNetworkRuntime(std::shared_ptr<GatewayServer> gateway,
                                             GatewayNetworkConfig netConfig,
                                             std::shared_ptr<GameGrpcClient> gameClient,
                                             std::shared_ptr<LobbyGrpcClient> lobbyClient)
    : gateway_(std::move(gateway)),
      config_(std::move(netConfig)),
      gameClient_(std::move(gameClient)),
      lobbyClient_(std::move(lobbyClient)) {}

GatewayNetworkRuntime::~GatewayNetworkRuntime() {
    stop();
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
                uint64_t userId = 0;
                if (auto sess = gateway_->getSession(sid); sess.has_value()) {
                    userId = sess->userId;
                }

                GameResult<ForwardedFrameReply> fwdRes = GameResult<ForwardedFrameReply>::err(
                    makeError(ErrorCode::RouteNotFound,
                              "no gRPC client registered for service: " + action.targetService));

                if (action.targetService == "game" && gameClient_) {
                    fwdRes = gameClient_->forwardClientFrame(
                        sid.value(), userId, msg.opcode, msg.payload);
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

    running_.store(true, std::memory_order_release);
    return GameResult<void>::ok(std::monostate{});
}

void GatewayNetworkRuntime::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    network_.stopAll();
}

bool GatewayNetworkRuntime::isRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
}

uint16_t GatewayNetworkRuntime::boundPort(Protocol protocol) const {
    return network_.boundPort(protocol);
}

cgs::foundation::GameNetworkManager& GatewayNetworkRuntime::networkManager() noexcept {
    return network_;
}

uint64_t GatewayNetworkRuntime::forwardedFrames() const noexcept {
    return forwardedFrames_.load(std::memory_order_relaxed);
}

}  // namespace cgs::service
