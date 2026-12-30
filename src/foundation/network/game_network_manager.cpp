/// @file game_network_manager.cpp
/// @brief GameNetworkManager implementation wrapping kcenon network_system.

#include "cgs/foundation/game_network_manager.hpp"

// kcenon facade headers (hidden behind PIMPL)
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <deque>
#include <kcenon/network/facade/dtls_facade.h>
#include <kcenon/network/facade/quic_facade.h>
#include <kcenon/network/facade/tcp_facade.h>
#include <kcenon/network/facade/udp_facade.h>
#include <kcenon/network/facade/websocket_facade.h>
#include <kcenon/network/interfaces/i_protocol_server.h>
#include <kcenon/network/interfaces/i_session.h>
#include <kcenon/network/result.h>
#include <kcenon/network/transport_security.h>
#include <mutex>
#include <shared_mutex>
#include <tuple>
#include <unordered_map>

namespace cgs::foundation {

namespace {

constexpr std::size_t kMinFrameSize = 6;                    // 4-byte length + 2-byte opcode
constexpr std::size_t kMaxFrameSize = 16u * 1024u * 1024u;  // 16 MiB safety bound

[[nodiscard]] bool isStreamProtocol(Protocol proto) noexcept {
    return proto == Protocol::TCP || proto == Protocol::QUIC;
}

[[nodiscard]] bool requiresTls(Protocol proto) noexcept {
    return proto == Protocol::QUIC || proto == Protocol::DTLS;
}

[[nodiscard]] bool supportsTls(Protocol proto) noexcept {
    return proto == Protocol::TCP || proto == Protocol::QUIC || proto == Protocol::DTLS;
}

}  // namespace

// ---------------------------------------------------------------------------
// NetworkMessage serialization
// ---------------------------------------------------------------------------

std::vector<uint8_t> NetworkMessage::serialize() const {
    // Wire format: [4-byte total length][2-byte opcode][payload]
    const uint32_t totalLen =
        static_cast<uint32_t>(sizeof(uint32_t) + sizeof(uint16_t) + payload.size());

    std::vector<uint8_t> buf;
    buf.resize(totalLen);

    // Network byte order (big-endian)
    buf[0] = static_cast<uint8_t>((totalLen >> 24) & 0xFF);
    buf[1] = static_cast<uint8_t>((totalLen >> 16) & 0xFF);
    buf[2] = static_cast<uint8_t>((totalLen >> 8) & 0xFF);
    buf[3] = static_cast<uint8_t>(totalLen & 0xFF);

    buf[4] = static_cast<uint8_t>((opcode >> 8) & 0xFF);
    buf[5] = static_cast<uint8_t>(opcode & 0xFF);

    if (!payload.empty()) {
        std::memcpy(buf.data() + 6, payload.data(), payload.size());
    }

    return buf;
}

std::optional<NetworkMessage> NetworkMessage::deserialize(const uint8_t* data, std::size_t size) {
    // Minimum: 4 (length) + 2 (opcode) = 6 bytes
    if (size < kMinFrameSize) {
        return std::nullopt;
    }

    // Read total length (network order)
    const uint32_t totalLen =
        (static_cast<uint32_t>(data[0]) << 24) | (static_cast<uint32_t>(data[1]) << 16) |
        (static_cast<uint32_t>(data[2]) << 8) | static_cast<uint32_t>(data[3]);

    if (totalLen < kMinFrameSize || totalLen > size) {
        return std::nullopt;
    }

    NetworkMessage msg;
    msg.opcode = static_cast<uint16_t>((static_cast<uint16_t>(data[4]) << 8) | data[5]);

    const auto payloadSize = totalLen - kMinFrameSize;
    if (payloadSize > 0) {
        msg.payload.assign(data + kMinFrameSize, data + kMinFrameSize + payloadSize);
    }

    return msg;
}

std::optional<NetworkMessage> NetworkMessage::deserialize(const std::vector<uint8_t>& data) {
    return deserialize(data.data(), data.size());
}

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

struct GameNetworkManager::Impl {
    // Per-session stream frame reassembly buffer (TCP and QUIC).
    struct SessionRxState {
        std::mutex mu;
        std::vector<uint8_t> buffer;
    };

    // Per-session bounded outbound queue for transport backpressure.
    struct SessionTxQueue {
        std::mutex mu;
        std::deque<std::vector<uint8_t>> pending;
    };

    // Active protocol servers keyed by protocol
    std::unordered_map<Protocol, std::shared_ptr<kcenon::network::interfaces::i_protocol_server>>
        servers;

    // Internal session data: maps our SessionId -> kcenon session + metadata
    struct InternalSession {
        Protocol protocol = Protocol::TCP;
        std::string kcSessionId;
        std::shared_ptr<kcenon::network::interfaces::i_session> kcSession;
        std::shared_ptr<SessionRxState> rxState;
        std::shared_ptr<SessionTxQueue> txQueue;
        SessionInfo info;
    };

    std::unordered_map<SessionId, InternalSession> sessions;
    // Reverse lookup: kcenon string ID -> our SessionId
    std::unordered_map<std::string, SessionId> reverseMap;

    // Opcode -> handler, plus optional fallback handler
    std::unordered_map<uint16_t, MessageHandler> handlers;
    MessageHandler defaultHandler;

    std::atomic<uint64_t> nextSessionId{1};
    std::atomic<std::size_t> maxPendingOutbound{256};

    mutable std::shared_mutex serverMutex;
    mutable std::shared_mutex sessionMutex;
    mutable std::shared_mutex handlerMutex;

    // Back-pointer for signal emission (non-owning, always valid during Impl lifetime)
    GameNetworkManager* owner = nullptr;

    SessionId allocateSessionId() {
        return SessionId(nextSessionId.fetch_add(1, std::memory_order_relaxed));
    }

    // Create a protocol server with the given port and optional TLS config.
    // Auto-start is disabled for UDP so callbacks are registered before the
    // socket starts receiving datagrams.
    std::shared_ptr<kcenon::network::interfaces::i_protocol_server> createServer(
        Protocol protocol, uint16_t port, const TlsConfig* tls = nullptr) {
        using namespace kcenon::network::facade;
        switch (protocol) {
            case Protocol::TCP: {
                tcp_facade::server_config cfg{};
                cfg.port = port;
                if (tls != nullptr) {
                    if (!tls->bindAddress.empty()) {
                        cfg.bind_address = tls->bindAddress;
                    }
                    cfg.use_ssl = true;
                    cfg.cert_path = tls->certPath;
                    cfg.key_path = tls->keyPath;
                    cfg.tls_version = "TLSv1.3";
                    if (tls->verifyPeer && !tls->caPath.empty()) {
                        kcenon::network::tls_policy_config pol{};
                        pol.cert_chain_path = tls->certPath;
                        pol.private_key_path = tls->keyPath;
                        pol.ca_bundle_path = tls->caPath;
                        pol.verify_peer = true;
                        cfg.security = kcenon::network::transport_security::tls_strict(pol);
                        cfg.explicit_security = true;
                    }
                }
                auto res = tcp_facade::create_server(cfg);
                return res.is_ok() ? res.value() : nullptr;
            }
            case Protocol::UDP: {
                udp_facade::server_config cfg{};
                cfg.port = port;
                cfg.auto_start = false;
                auto res = udp_facade::create_server(cfg);
                return res.is_ok() ? res.value() : nullptr;
            }
            case Protocol::WebSocket: {
                websocket_facade::server_config cfg{};
                cfg.port = port;
                auto res = websocket_facade::create_server(cfg);
                return res.is_ok() ? res.value() : nullptr;
            }
            case Protocol::QUIC: {
                if (tls == nullptr) {
                    return nullptr;
                }
                quic_facade::server_config cfg{};
                cfg.server_id = "cgs_quic_server";
                cfg.bind_address = tls->bindAddress.empty() ? "0.0.0.0" : tls->bindAddress;
                cfg.port = port;
                kcenon::network::tls_policy_config pol{};
                pol.cert_chain_path = tls->certPath;
                pol.private_key_path = tls->keyPath;
                // Only set ca_bundle_path on servers when mTLS is requested; setting it
                // activates SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT.
                if (tls->verifyPeer && !tls->caPath.empty()) {
                    pol.ca_bundle_path = tls->caPath;
                }
                cfg.security = kcenon::network::transport_security::tls_strict(pol);
                if (!tls->alpnProtocols.empty()) {
                    cfg.alpn_protocols = tls->alpnProtocols;
                }
                auto res = quic_facade::create_server(cfg);
                return res.is_ok() ? res.value() : nullptr;
            }
            case Protocol::DTLS: {
                if (tls == nullptr) {
                    return nullptr;
                }
                dtls_facade::server_config cfg{};
                cfg.server_id = "cgs_dtls_server";
                cfg.bind_address = tls->bindAddress.empty() ? "0.0.0.0" : tls->bindAddress;
                cfg.port = port;
                cfg.require_cookie_exchange = tls->requireCookieExchange;
                kcenon::network::tls_policy_config pol{};
                pol.cert_chain_path = tls->certPath;
                pol.private_key_path = tls->keyPath;
                if (tls->verifyPeer && !tls->caPath.empty()) {
                    pol.ca_bundle_path = tls->caPath;
                }
                cfg.security = kcenon::network::transport_security::tls_strict(pol);
                auto res = dtls_facade::create_server(cfg);
                return res.is_ok() ? res.value() : nullptr;
            }
        }
        return nullptr;
    }

    // Drain any queued outbound frames for a single session.
    std::size_t drainQueue(const std::shared_ptr<kcenon::network::interfaces::i_session>& kcSession,
                           const std::shared_ptr<SessionTxQueue>& txQueue) {
        if (!kcSession || !txQueue) {
            return 0;
        }
        std::size_t flushed = 0;
        std::lock_guard<std::mutex> lock(txQueue->mu);
        while (!txQueue->pending.empty()) {
            if (!kcSession->is_connected()) {
                txQueue->pending.clear();
                break;
            }
            auto attempt = txQueue->pending.front();
            auto res = kcSession->send(std::move(attempt));
            if (res.is_ok()) {
                txQueue->pending.pop_front();
                ++flushed;
                continue;
            }
            break;
        }
        return flushed;
    }

    std::size_t drainSession(SessionId sid) {
        std::shared_ptr<kcenon::network::interfaces::i_session> kcSession;
        std::shared_ptr<SessionTxQueue> txQueue;
        {
            std::shared_lock lock(sessionMutex);
            auto it = sessions.find(sid);
            if (it == sessions.end()) {
                return 0;
            }
            kcSession = it->second.kcSession;
            txQueue = it->second.txQueue;
        }
        return drainQueue(kcSession, txQueue);
    }

    GameResult<void> sendOrEnqueue(
        SessionId sid,
        const std::shared_ptr<kcenon::network::interfaces::i_session>& kcSession,
        const std::shared_ptr<SessionTxQueue>& txQueue,
        std::vector<uint8_t> wireData) {
        if (!kcSession || !kcSession->is_connected()) {
            return GameResult<void>::err(
                makeError(ErrorCode::ConnectionLost,
                          "session " + std::to_string(sid.value()) + " is closed"));
        }

        const auto maxQueue = maxPendingOutbound.load(std::memory_order_relaxed);
        bool backpressureOverflow = false;

        {
            std::lock_guard<std::mutex> lock(txQueue->mu);

            // Preserve FIFO order by flushing any previously queued frames first.
            while (!txQueue->pending.empty()) {
                auto attempt = txQueue->pending.front();
                auto res = kcSession->send(std::move(attempt));
                if (res.is_ok()) {
                    txQueue->pending.pop_front();
                    continue;
                }
                if (res.error().code == kcenon::network::error_code::backpressure_saturated) {
                    if (txQueue->pending.size() < maxQueue) {
                        txQueue->pending.push_back(std::move(wireData));
                        return GameResult<void>::ok(std::monostate{});
                    }
                    backpressureOverflow = true;
                    break;
                }
                return GameResult<void>::err(
                    makeError(ErrorCode::SendFailed,
                              "send failed for session " + std::to_string(sid.value())));
            }

            if (!backpressureOverflow) {
                if (maxQueue == 0) {
                    auto res = kcSession->send(std::move(wireData));
                    if (res.is_ok()) {
                        return GameResult<void>::ok(std::monostate{});
                    }
                    if (res.error().code == kcenon::network::error_code::backpressure_saturated) {
                        backpressureOverflow = true;
                    } else {
                        return GameResult<void>::err(
                            makeError(ErrorCode::SendFailed,
                                      "send failed for session " + std::to_string(sid.value())));
                    }
                } else {
                    auto attempt = wireData;
                    auto res = kcSession->send(std::move(attempt));
                    if (res.is_ok()) {
                        return GameResult<void>::ok(std::monostate{});
                    }
                    if (res.error().code == kcenon::network::error_code::backpressure_saturated) {
                        if (txQueue->pending.size() < maxQueue) {
                            txQueue->pending.push_back(std::move(wireData));
                            return GameResult<void>::ok(std::monostate{});
                        }
                        backpressureOverflow = true;
                    } else {
                        return GameResult<void>::err(
                            makeError(ErrorCode::SendFailed,
                                      "send failed for session " + std::to_string(sid.value())));
                    }
                }
            }
        }

        if (backpressureOverflow) {
            owner->onError.emit(sid, ErrorCode::BackpressureSaturated);
            return GameResult<void>::err(
                makeError(ErrorCode::BackpressureSaturated,
                          "outbound queue saturated for session " + std::to_string(sid.value())));
        }

        return GameResult<void>::ok(std::monostate{});
    }

    void dispatchMessage(SessionId sid, const NetworkMessage& msg) {
        MessageHandler handler;
        {
            std::shared_lock lock(handlerMutex);
            auto it = handlers.find(msg.opcode);
            if (it != handlers.end()) {
                handler = it->second;
            } else if (defaultHandler) {
                handler = defaultHandler;
            }
        }
        if (handler) {
            handler(sid, msg);
        }
    }

    // Wire up kcenon callbacks to our internal dispatch
    void setupCallbacks(std::shared_ptr<kcenon::network::interfaces::i_protocol_server>& server,
                        Protocol protocol) {
        server->set_connection_callback(
            [this, protocol](std::shared_ptr<kcenon::network::interfaces::i_session> kcSession) {
                auto sid = allocateSessionId();
                auto kcId = std::string(kcSession->id());
                auto now = std::chrono::steady_clock::now();

                InternalSession internal;
                internal.protocol = protocol;
                internal.kcSessionId = kcId;
                internal.kcSession = kcSession;
                internal.rxState = std::make_shared<SessionRxState>();
                internal.txQueue = std::make_shared<SessionTxQueue>();
                internal.info.id = sid;
                internal.info.protocol = protocol;
                internal.info.remoteAddress = GameNetworkManager::extractPeerHost(kcId);
                internal.info.connectedAt = now;
                internal.info.lastActivity = now;

                {
                    std::unique_lock lock(sessionMutex);
                    sessions.emplace(sid, std::move(internal));
                    reverseMap.emplace(kcId, sid);
                }

                // Drain queued backpressure frames whenever the session becomes writable.
                kcSession->set_writability_callback([this, sid]() { (void)drainSession(sid); });

                owner->onConnected.emit(sid);
            });

        server->set_receive_callback(
            [this, protocol](std::string_view kcId, const std::vector<uint8_t>& data) {
                SessionId sid;
                std::shared_ptr<SessionRxState> rxState;
                {
                    std::shared_lock lock(sessionMutex);
                    auto it = reverseMap.find(std::string(kcId));
                    if (it == reverseMap.end()) {
                        return;
                    }
                    sid = it->second;
                    auto sit = sessions.find(sid);
                    if (sit != sessions.end()) {
                        sit->second.info.lastActivity = std::chrono::steady_clock::now();
                        rxState = sit->second.rxState;
                    }
                }

                std::vector<NetworkMessage> frames;
                bool frameError = false;

                if (isStreamProtocol(protocol) && rxState) {
                    std::lock_guard<std::mutex> rxLock(rxState->mu);
                    rxState->buffer.insert(rxState->buffer.end(), data.begin(), data.end());

                    std::size_t offset = 0;
                    while (rxState->buffer.size() - offset >= kMinFrameSize) {
                        const uint8_t* ptr = rxState->buffer.data() + offset;
                        const uint32_t totalLen = (static_cast<uint32_t>(ptr[0]) << 24) |
                                                  (static_cast<uint32_t>(ptr[1]) << 16) |
                                                  (static_cast<uint32_t>(ptr[2]) << 8) |
                                                  static_cast<uint32_t>(ptr[3]);
                        if (totalLen < kMinFrameSize || totalLen > kMaxFrameSize) {
                            rxState->buffer.clear();
                            offset = 0;
                            frameError = true;
                            break;
                        }
                        if (rxState->buffer.size() - offset < totalLen) {
                            // Incomplete frame — wait for remaining stream bytes.
                            break;
                        }
                        auto msg = NetworkMessage::deserialize(ptr, totalLen);
                        if (!msg) {
                            rxState->buffer.clear();
                            offset = 0;
                            frameError = true;
                            break;
                        }
                        frames.push_back(std::move(*msg));
                        offset += totalLen;
                    }

                    if (offset > 0) {
                        if (offset >= rxState->buffer.size()) {
                            rxState->buffer.clear();
                        } else {
                            rxState->buffer.erase(
                                rxState->buffer.begin(),
                                rxState->buffer.begin() + static_cast<std::ptrdiff_t>(offset));
                        }
                    }
                } else {
                    std::size_t offset = 0;
                    while (offset + kMinFrameSize <= data.size()) {
                        const auto remaining = data.size() - offset;
                        auto msg = NetworkMessage::deserialize(data.data() + offset, remaining);
                        if (!msg) {
                            frameError = true;
                            break;
                        }
                        const uint32_t totalLen = (static_cast<uint32_t>(data[offset]) << 24) |
                                                  (static_cast<uint32_t>(data[offset + 1]) << 16) |
                                                  (static_cast<uint32_t>(data[offset + 2]) << 8) |
                                                  static_cast<uint32_t>(data[offset + 3]);
                        offset += totalLen;
                        frames.push_back(std::move(*msg));
                    }
                }

                for (const auto& msg : frames) {
                    dispatchMessage(sid, msg);
                }
                if (frameError) {
                    owner->onError.emit(sid, ErrorCode::InvalidMessage);
                }
            });

        server->set_disconnection_callback([this](std::string_view kcId) {
            SessionId sid;
            {
                std::unique_lock lock(sessionMutex);
                auto it = reverseMap.find(std::string(kcId));
                if (it == reverseMap.end()) {
                    return;
                }
                sid = it->second;
                sessions.erase(sid);
                reverseMap.erase(it);
            }

            owner->onDisconnected.emit(sid);
        });

        server->set_error_callback([this](std::string_view kcId, std::error_code ec) {
            SessionId sid;
            {
                std::shared_lock lock(sessionMutex);
                auto it = reverseMap.find(std::string(kcId));
                if (it == reverseMap.end()) {
                    return;
                }
                sid = it->second;
            }
            auto code = ErrorCode::Success;
            if (ec) {
                code = (ec.value() == kcenon::network::error_code::backpressure_saturated)
                           ? ErrorCode::BackpressureSaturated
                           : ErrorCode::NetworkError;
            }
            owner->onError.emit(sid, code);
        });
    }
};

// ---------------------------------------------------------------------------
// Construction / Destruction / Move
// ---------------------------------------------------------------------------

GameNetworkManager::GameNetworkManager() : impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
}

GameNetworkManager::~GameNetworkManager() {
    if (impl_) {
        stopAll();
    }
}

GameNetworkManager::GameNetworkManager(GameNetworkManager&& other) noexcept
    : impl_(std::move(other.impl_)) {
    if (impl_) {
        impl_->owner = this;
    }
}

GameNetworkManager& GameNetworkManager::operator=(GameNetworkManager&& other) noexcept {
    if (this != &other) {
        if (impl_) {
            stopAll();
        }
        impl_ = std::move(other.impl_);
        if (impl_) {
            impl_->owner = this;
        }
    }
    return *this;
}

// ---------------------------------------------------------------------------
// listen()
// ---------------------------------------------------------------------------

GameResult<void> GameNetworkManager::listen(uint16_t port, Protocol protocol) {
    if (requiresTls(protocol)) {
        return GameResult<void>::err(
            makeError(ErrorCode::TlsCertificateInvalid,
                      std::string(protocolName(protocol)) + " requires TLS configuration"));
    }

    {
        std::shared_lock lock(impl_->serverMutex);
        if (impl_->servers.count(protocol) > 0) {
            return GameResult<void>::err(makeError(
                ErrorCode::AlreadyExists,
                std::string("already listening on ") + std::string(protocolName(protocol))));
        }
    }

    auto server = impl_->createServer(protocol, port);
    if (!server) {
        return GameResult<void>::err(
            makeError(ErrorCode::ListenFailed,
                      "failed to create server for " + std::string(protocolName(protocol))));
    }

    impl_->setupCallbacks(server, protocol);

    auto result = server->start(port);
    if (result.is_err()) {
        return GameResult<void>::err(makeError(ErrorCode::ListenFailed,
                                               "failed to start " +
                                                   std::string(protocolName(protocol)) +
                                                   " server on port " + std::to_string(port)));
    }

    std::unique_lock lock(impl_->serverMutex);
    impl_->servers.emplace(protocol, std::move(server));
    return GameResult<void>::ok(std::monostate{});
}

// ---------------------------------------------------------------------------
// listen() with TLS (SRS-NFR-015)
// ---------------------------------------------------------------------------

GameResult<void> GameNetworkManager::listen(uint16_t port,
                                            Protocol protocol,
                                            const TlsConfig& tls) {
    if (!supportsTls(protocol)) {
        return GameResult<void>::err(
            makeError(ErrorCode::TlsNotSupported,
                      std::string(protocolName(protocol)) + " does not support TLS"));
    }

    if (!tls.isValid()) {
        return GameResult<void>::err(makeError(ErrorCode::TlsCertificateInvalid,
                                               "TLS config requires both certPath and keyPath"));
    }

    {
        std::shared_lock lock(impl_->serverMutex);
        if (impl_->servers.count(protocol) > 0) {
            return GameResult<void>::err(makeError(
                ErrorCode::AlreadyExists,
                std::string("already listening on ") + std::string(protocolName(protocol))));
        }
    }

    auto server = impl_->createServer(protocol, port, &tls);
    if (!server) {
        return GameResult<void>::err(
            makeError(ErrorCode::ListenFailed,
                      "failed to create TLS server for " + std::string(protocolName(protocol))));
    }

    impl_->setupCallbacks(server, protocol);

    auto result = server->start(port);
    if (result.is_err()) {
        return GameResult<void>::err(makeError(ErrorCode::TlsHandshakeFailed,
                                               "failed to start TLS " +
                                                   std::string(protocolName(protocol)) +
                                                   " server on port " + std::to_string(port)));
    }

    std::unique_lock lock(impl_->serverMutex);
    impl_->servers.emplace(protocol, std::move(server));
    return GameResult<void>::ok(std::monostate{});
}

// ---------------------------------------------------------------------------
// boundPort()
// ---------------------------------------------------------------------------

uint16_t GameNetworkManager::boundPort(Protocol protocol) const {
    std::shared_lock lock(impl_->serverMutex);
    auto it = impl_->servers.find(protocol);
    if (it == impl_->servers.end() || !it->second) {
        return 0;
    }
    return it->second->bound_port();
}

// ---------------------------------------------------------------------------
// stop()
// ---------------------------------------------------------------------------

GameResult<void> GameNetworkManager::stop(Protocol protocol) {
    std::shared_ptr<kcenon::network::interfaces::i_protocol_server> server;
    {
        std::unique_lock lock(impl_->serverMutex);
        auto it = impl_->servers.find(protocol);
        if (it == impl_->servers.end()) {
            return GameResult<void>::err(makeError(
                ErrorCode::NotFound, std::string(protocolName(protocol)) + " server not running"));
        }
        server = std::move(it->second);
        impl_->servers.erase(it);
    }

    if (server) {
        (void)server->stop();
    }

    // Clean up sessions for this protocol
    {
        std::unique_lock lock(impl_->sessionMutex);
        for (auto sit = impl_->sessions.begin(); sit != impl_->sessions.end();) {
            if (sit->second.protocol == protocol) {
                impl_->reverseMap.erase(sit->second.kcSessionId);
                sit = impl_->sessions.erase(sit);
            } else {
                ++sit;
            }
        }
    }

    return GameResult<void>::ok(std::monostate{});
}

// ---------------------------------------------------------------------------
// stopAll()
// ---------------------------------------------------------------------------

void GameNetworkManager::stopAll() {
    std::unordered_map<Protocol, std::shared_ptr<kcenon::network::interfaces::i_protocol_server>>
        toStop;
    {
        std::unique_lock lock(impl_->serverMutex);
        toStop.swap(impl_->servers);
    }

    for (auto& [proto, server] : toStop) {
        if (server) {
            (void)server->stop();
        }
    }

    std::unique_lock lock(impl_->sessionMutex);
    impl_->sessions.clear();
    impl_->reverseMap.clear();
}

// ---------------------------------------------------------------------------
// send()
// ---------------------------------------------------------------------------

GameResult<void> GameNetworkManager::send(SessionId session, const NetworkMessage& msg) {
    std::shared_ptr<kcenon::network::interfaces::i_session> kcSession;
    std::shared_ptr<Impl::SessionTxQueue> txQueue;
    {
        std::shared_lock lock(impl_->sessionMutex);
        auto it = impl_->sessions.find(session);
        if (it == impl_->sessions.end()) {
            return GameResult<void>::err(
                makeError(ErrorCode::SessionNotFound,
                          "session " + std::to_string(session.value()) + " not found"));
        }
        kcSession = it->second.kcSession;
        txQueue = it->second.txQueue;
    }

    return impl_->sendOrEnqueue(session, kcSession, txQueue, msg.serialize());
}

// ---------------------------------------------------------------------------
// broadcast()
// ---------------------------------------------------------------------------

GameResult<void> GameNetworkManager::broadcast(const NetworkMessage& msg) {
    auto wireData = msg.serialize();

    std::vector<std::tuple<SessionId,
                           std::shared_ptr<kcenon::network::interfaces::i_session>,
                           std::shared_ptr<Impl::SessionTxQueue>>>
        snapshot;
    {
        std::shared_lock lock(impl_->sessionMutex);
        snapshot.reserve(impl_->sessions.size());
        for (const auto& [sid, internal] : impl_->sessions) {
            if (internal.kcSession && internal.kcSession->is_connected()) {
                snapshot.emplace_back(sid, internal.kcSession, internal.txQueue);
            }
        }
    }

    for (const auto& [sid, kcSession, txQueue] : snapshot) {
        auto copy = wireData;
        (void)impl_->sendOrEnqueue(sid, kcSession, txQueue, std::move(copy));
    }
    return GameResult<void>::ok(std::monostate{});
}

// ---------------------------------------------------------------------------
// close()
// ---------------------------------------------------------------------------

void GameNetworkManager::close(SessionId session) {
    std::shared_ptr<kcenon::network::interfaces::i_session> kcSession;
    {
        std::shared_lock lock(impl_->sessionMutex);
        auto it = impl_->sessions.find(session);
        if (it == impl_->sessions.end()) {
            return;
        }
        kcSession = it->second.kcSession;
    }

    if (kcSession) {
        kcSession->close();
    }
    // Session removal happens in the disconnection callback
}

// ---------------------------------------------------------------------------
// Backpressure control
// ---------------------------------------------------------------------------

void GameNetworkManager::setMaxPendingOutboundMessages(std::size_t maxMessages) {
    impl_->maxPendingOutbound.store(maxMessages, std::memory_order_relaxed);
}

std::size_t GameNetworkManager::maxPendingOutboundMessages() const {
    return impl_->maxPendingOutbound.load(std::memory_order_relaxed);
}

std::size_t GameNetworkManager::pendingOutboundCount(SessionId id) const {
    std::shared_ptr<Impl::SessionTxQueue> txQueue;
    {
        std::shared_lock lock(impl_->sessionMutex);
        auto it = impl_->sessions.find(id);
        if (it == impl_->sessions.end()) {
            return 0;
        }
        txQueue = it->second.txQueue;
    }
    if (!txQueue) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(txQueue->mu);
    return txQueue->pending.size();
}

std::size_t GameNetworkManager::totalPendingOutboundCount() const {
    std::vector<std::shared_ptr<Impl::SessionTxQueue>> queues;
    {
        std::shared_lock lock(impl_->sessionMutex);
        queues.reserve(impl_->sessions.size());
        for (const auto& [sid, internal] : impl_->sessions) {
            if (internal.txQueue) {
                queues.push_back(internal.txQueue);
            }
        }
    }
    std::size_t total = 0;
    for (const auto& q : queues) {
        std::lock_guard<std::mutex> lock(q->mu);
        total += q->pending.size();
    }
    return total;
}

std::size_t GameNetworkManager::flushPendingOutbound() {
    std::vector<std::pair<std::shared_ptr<kcenon::network::interfaces::i_session>,
                          std::shared_ptr<Impl::SessionTxQueue>>>
        snapshot;
    {
        std::shared_lock lock(impl_->sessionMutex);
        snapshot.reserve(impl_->sessions.size());
        for (const auto& [sid, internal] : impl_->sessions) {
            if (internal.kcSession && internal.txQueue) {
                snapshot.emplace_back(internal.kcSession, internal.txQueue);
            }
        }
    }

    std::size_t flushed = 0;
    for (const auto& [kcSession, txQueue] : snapshot) {
        flushed += impl_->drainQueue(kcSession, txQueue);
    }
    return flushed;
}

// ---------------------------------------------------------------------------
// registerHandler() / unregisterHandler() / setDefaultHandler()
// ---------------------------------------------------------------------------

void GameNetworkManager::registerHandler(uint16_t opcode, MessageHandler handler) {
    std::unique_lock lock(impl_->handlerMutex);
    impl_->handlers[opcode] = std::move(handler);
}

void GameNetworkManager::unregisterHandler(uint16_t opcode) {
    std::unique_lock lock(impl_->handlerMutex);
    impl_->handlers.erase(opcode);
}

void GameNetworkManager::setDefaultHandler(MessageHandler handler) {
    std::unique_lock lock(impl_->handlerMutex);
    impl_->defaultHandler = std::move(handler);
}

// ---------------------------------------------------------------------------
// sessionInfo()
// ---------------------------------------------------------------------------

std::optional<SessionInfo> GameNetworkManager::sessionInfo(SessionId id) const {
    std::shared_lock lock(impl_->sessionMutex);
    auto it = impl_->sessions.find(id);
    if (it == impl_->sessions.end()) {
        return std::nullopt;
    }
    return it->second.info;
}

// ---------------------------------------------------------------------------
// sessionCount()
// ---------------------------------------------------------------------------

std::size_t GameNetworkManager::sessionCount() const {
    std::shared_lock lock(impl_->sessionMutex);
    return impl_->sessions.size();
}

std::string GameNetworkManager::extractPeerHost(std::string_view sessionId) {
    if (sessionId.empty()) {
        return {};
    }

    std::string_view endpoint = sessionId;
    if (auto atPos = endpoint.rfind('@'); atPos != std::string_view::npos) {
        endpoint = endpoint.substr(atPos + 1);
    }

    if (endpoint.empty()) {
        return std::string(sessionId);
    }

    // Bracketed IPv6 endpoint: [::1]:port or [::1]
    if (endpoint.front() == '[') {
        auto closeBracket = endpoint.find(']');
        if (closeBracket != std::string_view::npos && closeBracket > 1) {
            return std::string(endpoint.substr(1, closeBracket - 1));
        }
        return std::string(sessionId);
    }

    // Strip trailing :<port> only when there is a single colon (IPv4/hostname)
    // and the suffix is all numeric digits.
    const auto firstColon = endpoint.find(':');
    const auto lastColon = endpoint.rfind(':');
    if (firstColon != std::string_view::npos && firstColon == lastColon && firstColon > 0 &&
        lastColon + 1 < endpoint.size()) {
        const auto portPart = endpoint.substr(lastColon + 1);
        const bool allDigits = std::all_of(
            portPart.begin(), portPart.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
        if (allDigits) {
            return std::string(endpoint.substr(0, firstColon));
        }
    }

    return std::string(endpoint);
}

}  // namespace cgs::foundation
