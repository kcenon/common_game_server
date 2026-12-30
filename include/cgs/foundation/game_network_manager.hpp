#pragma once

/// @file game_network_manager.hpp
/// @brief GameNetworkManager wrapping kcenon network_system for game-specific
///        TCP/UDP/WebSocket communication.
///
/// Provides protocol-agnostic server management with message framing, session
/// tracking, and opcode-based dispatch. Part of the Network System Adapter
/// (SDS-MOD-004).

#include "cgs/foundation/game_result.hpp"
#include "cgs/foundation/signal.hpp"
#include "cgs/foundation/types.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace cgs::foundation {

/// Supported network transport protocols.
enum class Protocol : uint8_t { TCP, UDP, WebSocket, QUIC, DTLS };

/// Return the string name for a protocol.
constexpr std::string_view protocolName(Protocol proto) {
    switch (proto) {
        case Protocol::TCP:
            return "TCP";
        case Protocol::UDP:
            return "UDP";
        case Protocol::WebSocket:
            return "WebSocket";
        case Protocol::QUIC:
            return "QUIC";
        case Protocol::DTLS:
            return "DTLS";
    }
    return "Unknown";
}

/// TLS configuration for encrypted transport (SRS-NFR-015).
///
/// Supported for TCP (TLS 1.3), QUIC (RFC 9000 over OpenSSL 3.5+ native QUIC),
/// and DTLS (DTLS 1.2+ with stateless cookie exchange). Requesting TLS on
/// UDP or WebSocket returns ErrorCode::TlsNotSupported.
struct TlsConfig {
    /// Path to the PEM-encoded server certificate.
    std::string certPath;

    /// Path to the PEM-encoded private key.
    std::string keyPath;

    /// Optional path to CA certificate for client verification (mTLS).
    std::string caPath;

    /// Whether to verify client certificates (mutual TLS).
    bool verifyPeer = false;

    /// Bind address for listeners that accept an explicit address (TCP/QUIC/DTLS).
    std::string bindAddress = "0.0.0.0";

    /// Optional ALPN protocol list (used by QUIC; defaults to kcenon-quic when empty).
    std::vector<std::string> alpnProtocols;

    /// Require DTLS stateless cookie exchange for DoS amplification defense.
    bool requireCookieExchange = true;

    /// Validate that required fields are present.
    [[nodiscard]] bool isValid() const { return !certPath.empty() && !keyPath.empty(); }
};

/// Application-level message with opcode and binary payload.
///
/// Wire format (serialize/deserialize):
///   [4 bytes: total length (network order)]
///   [2 bytes: opcode (network order)]
///   [N bytes: payload]
struct NetworkMessage {
    uint16_t opcode = 0;
    std::vector<uint8_t> payload;

    /// Serialize to wire format: [4-byte length][2-byte opcode][payload].
    [[nodiscard]] std::vector<uint8_t> serialize() const;

    /// Deserialize from wire bytes. Returns nullopt on malformed input.
    [[nodiscard]] static std::optional<NetworkMessage> deserialize(const uint8_t* data,
                                                                   std::size_t size);

    /// Convenience overload.
    [[nodiscard]] static std::optional<NetworkMessage> deserialize(
        const std::vector<uint8_t>& data);
};

/// Callback invoked when a message with a specific opcode arrives.
using MessageHandler = std::function<void(SessionId, const NetworkMessage&)>;

/// Snapshot of a connected session's state.
struct SessionInfo {
    SessionId id;
    Protocol protocol;
    std::string remoteAddress;
    std::chrono::steady_clock::time_point connectedAt;
    std::chrono::steady_clock::time_point lastActivity;
};

/// Protocol-agnostic network manager wrapping kcenon's network_system.
///
/// Manages TCP/UDP/WebSocket servers, tracks sessions, and dispatches incoming
/// messages to registered opcode handlers. Uses PIMPL to hide all kcenon
/// implementation details from the public API.
///
/// Signals are provided for connection lifecycle events:
/// - onConnected:    SessionId of the newly connected client
/// - onDisconnected: SessionId of the disconnected client
/// - onError:        (SessionId, ErrorCode) when an error occurs on a session
///
/// Example:
/// @code
///   GameNetworkManager net;
///   net.onConnected.connect([](SessionId sid) {
///       std::cout << "session " << sid.value() << " connected\n";
///   });
///   net.registerHandler(0x01, [](SessionId sid, const NetworkMessage& msg) {
///       // handle login message
///   });
///   auto result = net.listen(8080, Protocol::TCP);
///   if (!result) { /* handle error */ }
/// @endcode
class GameNetworkManager {
public:
    GameNetworkManager();
    ~GameNetworkManager();

    // Non-copyable, movable.
    GameNetworkManager(const GameNetworkManager&) = delete;
    GameNetworkManager& operator=(const GameNetworkManager&) = delete;
    GameNetworkManager(GameNetworkManager&&) noexcept;
    GameNetworkManager& operator=(GameNetworkManager&&) noexcept;

    // ── Server lifecycle ────────────────────────────────────────────────────

    /// Start listening on the given port for the specified protocol.
    [[nodiscard]] GameResult<void> listen(uint16_t port, Protocol protocol);

    /// Start listening with TLS enabled (SRS-NFR-015).
    ///
    /// Supported for TCP (TLS 1.3), QUIC, and DTLS. Requesting TLS on UDP or
    /// WebSocket returns ErrorCode::TlsNotSupported.
    [[nodiscard]] GameResult<void> listen(uint16_t port, Protocol protocol, const TlsConfig& tls);

    /// Return the actual bound port for an active protocol server (useful with port 0).
    /// Returns 0 if the protocol server is not currently running.
    [[nodiscard]] uint16_t boundPort(Protocol protocol) const;

    /// Stop the server for a specific protocol.
    [[nodiscard]] GameResult<void> stop(Protocol protocol);

    /// Stop all protocol servers.
    void stopAll();

    // ── Session I/O ─────────────────────────────────────────────────────────

    /// Send a framed NetworkMessage to a specific session.
    /// Buffers outbound frames up to maxPendingOutboundMessages() when the
    /// underlying kcenon session reports backpressure saturation.
    [[nodiscard]] GameResult<void> send(SessionId session, const NetworkMessage& msg);

    /// Broadcast a framed NetworkMessage to all connected sessions.
    [[nodiscard]] GameResult<void> broadcast(const NetworkMessage& msg);

    /// Close a specific session.
    void close(SessionId session);

    // ── Backpressure control ────────────────────────────────────────────────

    /// Configure the per-session bounded outbound queue limit for backpressure.
    /// Default is 256 messages. Setting 0 disables queueing and fails immediately
    /// with ErrorCode::BackpressureSaturated when the transport send queue is full.
    void setMaxPendingOutboundMessages(std::size_t maxMessages);

    /// Return the current per-session outbound backpressure queue limit.
    [[nodiscard]] std::size_t maxPendingOutboundMessages() const;

    /// Return the number of outbound messages queued for a specific session.
    [[nodiscard]] std::size_t pendingOutboundCount(SessionId id) const;

    /// Return the total number of outbound messages queued across all sessions.
    [[nodiscard]] std::size_t totalPendingOutboundCount() const;

    /// Attempt to flush all queued outbound messages across connected sessions.
    /// Returns the number of frames flushed.
    std::size_t flushPendingOutbound();

    // ── Message handlers ────────────────────────────────────────────────────

    /// Register a handler for a specific opcode.
    void registerHandler(uint16_t opcode, MessageHandler handler);

    /// Remove the handler for a specific opcode.
    void unregisterHandler(uint16_t opcode);

    /// Register a fallback handler invoked when no opcode-specific handler exists.
    void setDefaultHandler(MessageHandler handler);

    // ── Queries ─────────────────────────────────────────────────────────────

    /// Get information about a specific session.
    [[nodiscard]] std::optional<SessionInfo> sessionInfo(SessionId id) const;

    /// Get the total number of connected sessions across all protocols.
    [[nodiscard]] std::size_t sessionCount() const;

    /// Extract normalized peer IP address from an internal kcenon session ID
    /// (e.g., "<server_id>-<seq>@127.0.0.1:54321" -> "127.0.0.1",
    /// "<server_id>-<seq>@[::1]:54321" -> "::1").
    [[nodiscard]] static std::string extractPeerHost(std::string_view sessionId);

    // ── Signals ─────────────────────────────────────────────────────────────

    Signal<SessionId> onConnected;
    Signal<SessionId> onDisconnected;
    Signal<SessionId, ErrorCode> onError;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cgs::foundation
