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
#include <cstddef>
#include <cstdint>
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
};

/// Client-side load-balancing strategy across multiple gRPC endpoints.
enum class RpcLoadBalancePolicy : uint8_t {
    RoundRobin = 0,
    PickFirst = 1,
};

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

}  // namespace rpc_codec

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

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cgs::service
