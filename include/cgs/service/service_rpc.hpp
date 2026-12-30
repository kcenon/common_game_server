#pragma once

/// @file service_rpc.hpp
/// @brief Shared inter-service gRPC over HTTP/2 + TLS transport backed by
///        kcenon::network 2.0.0 (`grpc_server` / `grpc_client`) and
///        kcenon::container::value_container (MessagePack encoding).
///
/// Uses PIMPL to keep all kcenon::network and OpenSSL headers out of public CGS
/// headers. Propagates W3C `traceparent` metadata into GameMetrics and
/// CorrelationScope, and preserves exact CGS negative ErrorCode values via
/// gRPC trailers.

#include "cgs/foundation/game_result.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <kcenon/container/container.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace cgs::service {

// ── Ephemeral self-signed TLS certificate helper ────────────────────────────

/// RAII handle for temporary self-signed PEM certificate and key files.
///
/// Automatically deletes the generated files when destroyed. Useful for
/// internal cluster development, local launches without pre-provisioned PKI,
/// and integration tests requiring TLS 1.3 (ADR-028).
struct EphemeralTlsCerts {
    std::string certPath;
    std::string keyPath;

    EphemeralTlsCerts() = default;
    EphemeralTlsCerts(std::string cert, std::string key) noexcept
        : certPath(std::move(cert)), keyPath(std::move(key)) {}
    ~EphemeralTlsCerts();

    EphemeralTlsCerts(const EphemeralTlsCerts&) = delete;
    EphemeralTlsCerts& operator=(const EphemeralTlsCerts&) = delete;
    EphemeralTlsCerts(EphemeralTlsCerts&& other) noexcept;
    EphemeralTlsCerts& operator=(EphemeralTlsCerts&& other) noexcept;

    [[nodiscard]] bool isValid() const noexcept { return !certPath.empty() && !keyPath.empty(); }

private:
    void cleanup() noexcept;
};

/// Generate a 2048-bit RSA self-signed localhost certificate (CN=localhost,
/// SAN=DNS:localhost,IP:127.0.0.1) in the system temporary directory.
[[nodiscard]] cgs::foundation::GameResult<EphemeralTlsCerts> generateSelfSignedTlsCerts(
    std::string_view tag);

// ── Configuration types ─────────────────────────────────────────────────────

/// TLS policy configuration for inter-service gRPC/HTTP2 servers and clients.
struct RpcTlsConfig {
    /// Server certificate chain path (PEM).
    std::string certPath;

    /// Server private key path (PEM).
    std::string keyPath;

    /// CA bundle path (PEM). On clients, enables strict TLS verification;
    /// on servers, enables mutual TLS only when verifyPeer is true.
    std::string caPath;

    /// Expected TLS SNI / certificate subject name (client side).
    std::string serverName = "localhost";

    /// Require client certificates on servers (mTLS).
    bool verifyPeer = false;

    /// Automatically generate an ephemeral localhost certificate on servers
    /// when certPath and keyPath are both empty.
    bool autoGenerateSelfSigned = true;
};

/// Server configuration for ServiceRpcServer.
struct ServiceRpcServerConfig {
    std::string serviceName = "cgs.service";
    std::string bindAddress = "0.0.0.0";
    uint16_t port = 0;
    RpcTlsConfig tls;
    std::size_t maxMessageBytes = 4u * 1024u * 1024u;
    /// Enable gzip compression for HTTP/2 response bodies (default: true).
    bool enableGzipCompression = true;

    /// Minimum interval between suppressed network warnings.
    std::chrono::milliseconds logRateLimitInterval{1000};
};

/// Client-side load-balancing strategy across multiple gRPC endpoints.
enum class RpcLoadBalancePolicy : uint8_t {
    RoundRobin = 0,
    PickFirst = 1,
};

/// Circuit breaker state exposed by ServiceRpcClient.
enum class RpcCircuitState : uint8_t {
    Closed = 0,
    Open = 1,
    HalfOpen = 2,
};

/// Custom server-side gRPC interceptor invoked before every RPC dispatch.
using RpcInterceptor = std::function<cgs::foundation::GameResult<void>(
    std::string_view fullMethod, const std::vector<std::pair<std::string, std::string>>& metadata)>;

/// Host and port pair identifying a remote gRPC endpoint.
struct RpcEndpoint {
    std::string host = "127.0.0.1";
    uint16_t port = 0;
};

/// Parse an endpoint string such as "host:port", "https://host:port", or "[::1]:9001".
[[nodiscard]] std::optional<RpcEndpoint> parseRpcEndpoint(std::string_view raw);

/// Client configuration for ServiceRpcClient.
struct ServiceRpcClientConfig {
    std::string clientId = "cgs_rpc_client";
    std::vector<RpcEndpoint> endpoints;
    RpcTlsConfig tls;
    std::chrono::milliseconds timeout{5000};
    RpcLoadBalancePolicy lbPolicy = RpcLoadBalancePolicy::RoundRobin;
    bool autoReconnect = true;
    std::size_t maxMessageBytes = 4u * 1024u * 1024u;
    bool enableGzipCompression = false;
    bool enableCircuitBreaker = true;
    std::size_t circuitFailureThreshold = 5;
    std::size_t circuitSuccessThreshold = 2;
    std::chrono::milliseconds circuitResetTimeout{5000};
};

/// Per-call context extracted from incoming gRPC request metadata.
struct RpcCallContext {
    std::string fullMethod;
    std::string traceparent;
    std::string traceId;
    std::string spanId;
};

/// Unary RPC handler operating on kcenon::container::value_container payloads.
using RpcUnaryHandler =
    std::function<cgs::foundation::GameResult<kcenon::container::value_container>(
        const RpcCallContext&, const kcenon::container::value_container&)>;

/// Optional reply returned by a downstream service handling a forwarded client frame.
struct ForwardedFrameReply {
    bool hasReply = false;
    uint16_t replyOpcode = 0;
    std::vector<uint8_t> replyPayload;
};

/// Custom handler for client frames forwarded by the Gateway over gRPC.
using ClientFrameHandler = std::function<cgs::foundation::GameResult<ForwardedFrameReply>(
    uint64_t sessionId, uint64_t userId, uint16_t opcode, const std::vector<uint8_t>& payload)>;

/// Server-initiated push frame sent from Game/Lobby through Gateway to clients.
struct ServerPushFrame {
    std::vector<uint64_t> targetSessionIds;
    std::vector<uint64_t> targetUserIds;
    uint16_t opcode = 0;
    std::vector<uint8_t> payload;
    std::string traceparent;

    // Optional control directives for stateful routing and live migration.
    std::string assignGameNode;
    uint32_t assignInstanceId = 0;
    bool initiateTransfer = false;
    bool disconnectAfter = false;
};

/// Batch of server-initiated push frames tagged with the originating node ID.
struct ServerPushBatch {
    std::string sourceNodeId;
    std::vector<ServerPushFrame> frames;
};

/// Server-streaming RPC handler returning 0 or more MessagePack frames.
using RpcServerStreamHandler =
    std::function<cgs::foundation::GameResult<std::vector<kcenon::container::value_container>>(
        const RpcCallContext&, const kcenon::container::value_container&)>;

/// Unary push-batch handler invoked by GatewayPushServer.
using PushBatchHandler = std::function<cgs::foundation::GameResult<uint64_t>(
    const RpcCallContext&, const ServerPushBatch&)>;

// ── ValueContainer codec helpers (MessagePack-safe) ─────────────────────────

namespace rpc_codec {

/// Store a uint64_t safely for MessagePack (avoids upstream > INT64_MAX decode issue).
inline void setU64(kcenon::container::value_container& vc, std::string_view key, uint64_t val) {
    vc.set(key, static_cast<long long>(val));
}

inline void setI64(kcenon::container::value_container& vc, std::string_view key, int64_t val) {
    vc.set(key, static_cast<long long>(val));
}

inline void setU32(kcenon::container::value_container& vc, std::string_view key, uint32_t val) {
    vc.set(key, static_cast<unsigned int>(val));
}

inline void setU16(kcenon::container::value_container& vc, std::string_view key, uint16_t val) {
    vc.set(key, static_cast<unsigned int>(val));
}

inline void setBool(kcenon::container::value_container& vc, std::string_view key, bool val) {
    vc.set(key, val);
}

inline void setDouble(kcenon::container::value_container& vc, std::string_view key, double val) {
    vc.set(key, val);
}

inline void setString(kcenon::container::value_container& vc,
                      std::string_view key,
                      const std::string& val) {
    vc.set(key, val);
}

inline void setBytes(kcenon::container::value_container& vc,
                     std::string_view key,
                     const std::vector<uint8_t>& val) {
    vc.set(key, val);
}

template <typename T>
[[nodiscard]] inline T getNumber(const kcenon::container::value_container& vc,
                                 std::string_view key,
                                 T fallback = T{}) {
    auto opt = vc.get(key);
    if (!opt.has_value()) {
        return fallback;
    }
    return std::visit(
        [fallback](const auto& v) -> T {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_arithmetic_v<V> && !std::is_same_v<V, bool>) {
                return static_cast<T>(v);
            }
            return fallback;
        },
        opt->data);
}

[[nodiscard]] inline uint64_t getU64(const kcenon::container::value_container& vc,
                                     std::string_view key,
                                     uint64_t fallback = 0) {
    auto opt = vc.get(key);
    if (!opt.has_value()) {
        return fallback;
    }
    return std::visit(
        [fallback](const auto& v) -> uint64_t {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<V, long long>) {
                return static_cast<uint64_t>(v);
            } else if constexpr (std::is_arithmetic_v<V> && !std::is_same_v<V, bool>) {
                return static_cast<uint64_t>(v);
            }
            return fallback;
        },
        opt->data);
}

[[nodiscard]] inline int64_t getI64(const kcenon::container::value_container& vc,
                                    std::string_view key,
                                    int64_t fallback = 0) {
    return getNumber<int64_t>(vc, key, fallback);
}

[[nodiscard]] inline uint32_t getU32(const kcenon::container::value_container& vc,
                                     std::string_view key,
                                     uint32_t fallback = 0) {
    return getNumber<uint32_t>(vc, key, fallback);
}

[[nodiscard]] inline uint16_t getU16(const kcenon::container::value_container& vc,
                                     std::string_view key,
                                     uint16_t fallback = 0) {
    return getNumber<uint16_t>(vc, key, fallback);
}

[[nodiscard]] inline double getDouble(const kcenon::container::value_container& vc,
                                      std::string_view key,
                                      double fallback = 0.0) {
    return getNumber<double>(vc, key, fallback);
}

[[nodiscard]] inline bool getBool(const kcenon::container::value_container& vc,
                                  std::string_view key,
                                  bool fallback = false) {
    auto opt = vc.get(key);
    if (!opt.has_value()) {
        return fallback;
    }
    return std::visit(
        [fallback](const auto& v) -> bool {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<V, bool>) {
                return v;
            }
            return fallback;
        },
        opt->data);
}

[[nodiscard]] inline std::string getString(const kcenon::container::value_container& vc,
                                           std::string_view key,
                                           std::string fallback = {}) {
    auto opt = vc.get(key);
    if (!opt.has_value()) {
        return fallback;
    }
    return std::visit(
        [&fallback](const auto& v) -> std::string {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<V, std::string>) {
                return v;
            }
            return fallback;
        },
        opt->data);
}

[[nodiscard]] inline std::vector<uint8_t> getBytes(const kcenon::container::value_container& vc,
                                                   std::string_view key) {
    auto opt = vc.get(key);
    if (!opt.has_value()) {
        return {};
    }
    return std::visit(
        [](const auto& v) -> std::vector<uint8_t> {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<V, std::vector<uint8_t>>) {
                return v;
            }
            return {};
        },
        opt->data);
}

inline void setStringList(kcenon::container::value_container& vc,
                          std::string_view prefix,
                          const std::vector<std::string>& items) {
    const std::string p(prefix);
    setU32(vc, p + ".count", static_cast<uint32_t>(items.size()));
    for (std::size_t i = 0; i < items.size(); ++i) {
        setString(vc, p + "." + std::to_string(i), items[i]);
    }
}

[[nodiscard]] inline std::vector<std::string> getStringList(
    const kcenon::container::value_container& vc, std::string_view prefix) {
    const std::string p(prefix);
    const auto count = getU32(vc, p + ".count", 0);
    std::vector<std::string> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        out.push_back(getString(vc, p + "." + std::to_string(i)));
    }
    return out;
}

inline void setU64List(kcenon::container::value_container& vc,
                       std::string_view prefix,
                       const std::vector<uint64_t>& items) {
    const std::string p(prefix);
    setU32(vc, p + ".count", static_cast<uint32_t>(items.size()));
    for (std::size_t i = 0; i < items.size(); ++i) {
        setU64(vc, p + "." + std::to_string(i), items[i]);
    }
}

[[nodiscard]] inline std::vector<uint64_t> getU64List(const kcenon::container::value_container& vc,
                                                      std::string_view prefix) {
    const std::string p(prefix);
    const auto count = getU32(vc, p + ".count", 0);
    std::vector<uint64_t> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        out.push_back(getU64(vc, p + "." + std::to_string(i)));
    }
    return out;
}

inline void encodePushFrame(kcenon::container::value_container& vc,
                            std::string_view prefix,
                            const ServerPushFrame& frame) {
    const std::string p(prefix);
    setU64List(vc, p + "session_ids", frame.targetSessionIds);
    setU64List(vc, p + "user_ids", frame.targetUserIds);
    setU16(vc, p + "opcode", frame.opcode);
    setBytes(vc, p + "payload", frame.payload);
    setString(vc, p + "traceparent", frame.traceparent);
    setString(vc, p + "assign_game_node", frame.assignGameNode);
    setU32(vc, p + "assign_instance_id", frame.assignInstanceId);
    setBool(vc, p + "initiate_transfer", frame.initiateTransfer);
    setBool(vc, p + "disconnect_after", frame.disconnectAfter);
}

[[nodiscard]] inline ServerPushFrame decodePushFrame(const kcenon::container::value_container& vc,
                                                     std::string_view prefix = "") {
    const std::string p(prefix);
    ServerPushFrame frame;
    frame.targetSessionIds = getU64List(vc, p + "session_ids");
    frame.targetUserIds = getU64List(vc, p + "user_ids");
    frame.opcode = getU16(vc, p + "opcode");
    frame.payload = getBytes(vc, p + "payload");
    frame.traceparent = getString(vc, p + "traceparent");
    frame.assignGameNode = getString(vc, p + "assign_game_node");
    frame.assignInstanceId = getU32(vc, p + "assign_instance_id");
    frame.initiateTransfer = getBool(vc, p + "initiate_transfer");
    frame.disconnectAfter = getBool(vc, p + "disconnect_after");
    return frame;
}

inline void encodePushBatch(kcenon::container::value_container& vc, const ServerPushBatch& batch) {
    setString(vc, "source_node_id", batch.sourceNodeId);
    setU32(vc, "frame_count", static_cast<uint32_t>(batch.frames.size()));
    for (std::size_t i = 0; i < batch.frames.size(); ++i) {
        encodePushFrame(vc, "f." + std::to_string(i) + ".", batch.frames[i]);
    }
}

[[nodiscard]] inline ServerPushBatch decodePushBatch(const kcenon::container::value_container& vc) {
    ServerPushBatch batch;
    batch.sourceNodeId = getString(vc, "source_node_id");
    const auto count = getU32(vc, "frame_count", 0);
    batch.frames.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        batch.frames.push_back(decodePushFrame(vc, "f." + std::to_string(i) + "."));
    }
    return batch;
}

}  // namespace rpc_codec

// ── PushStreamQueue ─────────────────────────────────────────────────────────

/// Thread-safe bounded outbound queue backing server-streaming push RPCs.
class PushStreamQueue {
public:
    explicit PushStreamQueue(std::size_t maxQueueSize = 4096);

    /// Enqueue a push frame. Drops and counts overflow when full.
    bool enqueue(ServerPushFrame frame);

    /// Enqueue every frame in a batch, returning the number accepted.
    std::size_t enqueueBatch(const ServerPushBatch& batch);

    /// Block up to `waitTimeout` until frames arrive or stopped, then drain up to `maxFrames`.
    [[nodiscard]] std::vector<ServerPushFrame> drain(uint32_t maxFrames,
                                                     std::chrono::milliseconds waitTimeout);

    /// Wake all waiters cleanly so streams flush and exit on shutdown.
    void stop();

    /// Clear stopped flag so the queue can be reused after restart.
    void reset();

    [[nodiscard]] std::size_t pendingCount() const;
    [[nodiscard]] uint64_t droppedCount() const noexcept;

    /// Actively probe health of all configured endpoints and update circuit state.
    [[nodiscard]] std::size_t refreshEndpointHealth(std::string_view serviceName = "");

    /// Inspect current client circuit-breaker state.
    [[nodiscard]] RpcCircuitState circuitState() const noexcept;

    /// Reset circuit breaker back to Closed state.
    void resetCircuitBreaker();

private:
    std::size_t maxQueueSize_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<ServerPushFrame> queue_;
    bool stopped_ = false;
    std::atomic<uint64_t> dropped_{0};
};

// ── ServiceRpcServer ────────────────────────────────────────────────────────

/// Inter-service gRPC server backed by kcenon::network::core::grpc_server.
class ServiceRpcServer {
public:
    explicit ServiceRpcServer(ServiceRpcServerConfig config = {});
    ~ServiceRpcServer();

    ServiceRpcServer(const ServiceRpcServer&) = delete;
    ServiceRpcServer& operator=(const ServiceRpcServer&) = delete;

    /// Register a unary RPC method (e.g. "/cgs.auth.v1.AuthService/Login").
    void registerUnary(std::string fullMethod, RpcUnaryHandler handler);

    /// Register a server-streaming RPC method returning multiple MessagePack frames.
    void registerServerStreaming(std::string fullMethod, RpcServerStreamHandler handler);

    /// Register a gRPC interceptor applied before dispatching any RPC.
    void addInterceptor(RpcInterceptor interceptor);

    /// Start listening over HTTP/2 + TLS (ALPN "h2") with gRPC Health and Reflection.
    [[nodiscard]] cgs::foundation::GameResult<void> start();

    /// Stop the server and mark health status NOT_SERVING.
    void stop();

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] uint16_t boundPort() const noexcept;

    /// Return the active server certificate PEM path (configured or auto-generated).
    [[nodiscard]] const std::string& activeCertPath() const noexcept;

    /// Update gRPC standard health service status ("" and configured serviceName).
    void setServing(bool serving);

    /// Total unary RPC requests handled by this server.
    [[nodiscard]] uint64_t requestCount() const noexcept;

    /// Total unary RPC requests received with a valid W3C `traceparent` header.
    [[nodiscard]] uint64_t tracedRequestCount() const noexcept;

    /// Total RPC calls observed by registered gRPC interceptors.
    [[nodiscard]] uint64_t interceptorCallCount() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ── ServiceRpcClient ────────────────────────────────────────────────────────

/// Persistent multiplexed gRPC client backed by kcenon::network::core::grpc_client.
class ServiceRpcClient {
public:
    explicit ServiceRpcClient(ServiceRpcClientConfig config = {});
    ~ServiceRpcClient();

    ServiceRpcClient(const ServiceRpcClient&) = delete;
    ServiceRpcClient& operator=(const ServiceRpcClient&) = delete;

    /// Connect to all configured gRPC endpoints.
    [[nodiscard]] cgs::foundation::GameResult<void> connect();

    /// Disconnect from all gRPC endpoints.
    void disconnect();

    [[nodiscard]] bool isConnected() const noexcept;

    /// Query standard gRPC Health Checking Protocol (`grpc.health.v1.Health/Check`).
    /// Returns true if the remote service reports SERVING.
    [[nodiscard]] cgs::foundation::GameResult<bool> checkHealth(
        std::string_view serviceName = "") const;

    /// Execute a unary RPC with MessagePack-encoded value_container request/response.
    /// Automatically creates a W3C trace span, injects `traceparent` metadata, and
    /// restores exact CGS negative ErrorCode values from gRPC error trailers.
    [[nodiscard]] cgs::foundation::GameResult<kcenon::container::value_container> callUnary(
        const std::string& fullMethod, const kcenon::container::value_container& request);

    /// Execute a server-streaming RPC receiving zero or more MessagePack frames.
    [[nodiscard]] cgs::foundation::GameResult<std::vector<kcenon::container::value_container>>
    callServerStreaming(const std::string& fullMethod,
                        const kcenon::container::value_container& request);

    /// Actively probe health of all configured endpoints and update circuit state.
    [[nodiscard]] std::size_t refreshEndpointHealth(std::string_view serviceName = "");

    /// Inspect current client circuit-breaker state.
    [[nodiscard]] RpcCircuitState circuitState() const noexcept;

    /// Reset circuit breaker back to Closed state.
    void resetCircuitBreaker();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ── Shared Push-Stream RPC Helpers & GatewayPushService ─────────────────────

/// Register a standard `StreamPushFrames` server-streaming handler backed by `queue`.
void registerPushStreamMethod(ServiceRpcServer& rpcServer,
                              std::string fullMethod,
                              PushStreamQueue& queue);

/// Pull pending `ServerPushFrame` items from a downstream `StreamPushFrames` RPC.
[[nodiscard]] cgs::foundation::GameResult<std::vector<ServerPushFrame>> pullPushStreamMethod(
    ServiceRpcClient& rpcClient,
    const std::string& fullMethod,
    uint32_t maxFrames = 64,
    std::chrono::milliseconds waitTimeout = std::chrono::milliseconds(50));

/// Exposes `/cgs.gateway.v1.GatewayPushService/PushFrames` for reverse batch pushes.
class GatewayPushServer {
public:
    static constexpr std::string_view kServiceName = "cgs.gateway.v1.GatewayPushService";

    GatewayPushServer(PushBatchHandler handler, ServiceRpcServerConfig rpcConfig = {});
    ~GatewayPushServer();

    GatewayPushServer(const GatewayPushServer&) = delete;
    GatewayPushServer& operator=(const GatewayPushServer&) = delete;

    [[nodiscard]] cgs::foundation::GameResult<void> start();
    void stop();
    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] uint16_t boundPort() const noexcept;
    [[nodiscard]] const std::string& activeCertPath() const noexcept;
    void setServing(bool serving);
    [[nodiscard]] uint64_t requestCount() const noexcept;
    [[nodiscard]] uint64_t tracedRequestCount() const noexcept;

private:
    PushBatchHandler handler_;
    ServiceRpcServer rpcServer_;
};

/// Persistent client for pushing frame batches directly into a GatewayPushServer.
class GatewayPushClient {
public:
    explicit GatewayPushClient(ServiceRpcClientConfig rpcConfig);
    ~GatewayPushClient();

    GatewayPushClient(const GatewayPushClient&) = delete;
    GatewayPushClient& operator=(const GatewayPushClient&) = delete;

    [[nodiscard]] cgs::foundation::GameResult<void> connect();
    void disconnect();
    [[nodiscard]] bool isConnected() const noexcept;
    [[nodiscard]] cgs::foundation::GameResult<bool> checkHealth() const;

    [[nodiscard]] cgs::foundation::GameResult<uint64_t> pushFrames(const ServerPushBatch& batch);

    /// Actively probe health of all configured endpoints and update circuit state.
    [[nodiscard]] std::size_t refreshEndpointHealth(std::string_view serviceName = "");

    /// Inspect current client circuit-breaker state.
    [[nodiscard]] RpcCircuitState circuitState() const noexcept;

    /// Reset circuit breaker back to Closed state.
    void resetCircuitBreaker();

private:
    ServiceRpcClient rpcClient_;
};

}  // namespace cgs::service
