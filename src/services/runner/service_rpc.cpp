/// @file service_rpc.cpp
/// @brief Shared inter-service gRPC over HTTP/2 + TLS transport implementation.

#include "cgs/service/service_rpc.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_logger.hpp"
#include "cgs/foundation/game_metrics.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <kcenon/common/resilience/circuit_breaker.h>
#include <kcenon/network/clock.h>
#include <kcenon/network/facade/grpc_facade.h>
#include <kcenon/network/grpc/grpc_types.h>
#include <kcenon/network/observability.h>
#include <kcenon/network/result.h>
#include <kcenon/network/transport_security.h>
#include <mutex>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <span>
#include <unordered_map>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace cgs::service {

namespace {

using cgs::foundation::CorrelationScope;
using cgs::foundation::ErrorCode;
using cgs::foundation::GameMetrics;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;

constexpr std::string_view kErrorCodeTrailer = "cgs-error-code";
constexpr std::string_view kTraceparentHeader = "traceparent";
constexpr const char* kMethodGatewayPushFrames = "/cgs.gateway.v1.GatewayPushService/PushFrames";

template <typename RespT>
void setGrpcErrorResponse(RespT& resp,
                          kcenon::network::grpc::grpc_status_code code,
                          std::string message,
                          ErrorCode cgsCode) {
    resp.status = kcenon::network::grpc::grpc_status{code, std::move(message)};
    resp.trailers.emplace_back(std::string(kErrorCodeTrailer),
                               std::to_string(static_cast<int>(cgsCode)));
}

class GameLoggerNetworkSink final : public kcenon::network::log_sink {
public:
    void write(kcenon::network::log_level level,
               std::string_view category,
               std::string_view message) override {
        using cgs::foundation::GameLogger;
        using cgs::foundation::LogCategory;
        using cgs::foundation::LogLevel;
        LogLevel mapped = LogLevel::Info;
        switch (level) {
            case kcenon::network::log_level::trace:
                mapped = LogLevel::Trace;
                break;
            case kcenon::network::log_level::debug:
                mapped = LogLevel::Debug;
                break;
            case kcenon::network::log_level::info:
                mapped = LogLevel::Info;
                break;
            case kcenon::network::log_level::warn:
                mapped = LogLevel::Warning;
                break;
            case kcenon::network::log_level::error:
                mapped = LogLevel::Error;
                break;
        }
        auto& logger = GameLogger::instance();
        if (logger.isEnabled(mapped, LogCategory::Network)) {
            logger.log(
                mapped, LogCategory::Network, std::string(category) + ": " + std::string(message));
        }
    }
};

struct NetworkObservabilityBridge {
    kcenon::network::steady_clock_source clock;
    GameLoggerNetworkSink logSink;
    kcenon::network::runtime_metrics netMetrics;
    std::unique_ptr<kcenon::network::rate_limited_logger> netLogger;

    explicit NetworkObservabilityBridge(
        std::chrono::milliseconds minInterval = std::chrono::milliseconds(1000)) {
        resetLogRateLimit(minInterval);
    }

    void resetLogRateLimit(std::chrono::milliseconds minInterval) {
        netLogger = std::make_unique<kcenon::network::rate_limited_logger>(
            &logSink, &clock, &netMetrics, minInterval);
    }

    void exportGauges() const {
        auto& gm = GameMetrics::instance();
        gm.setGauge(
            "cgs_rpc_net_connections_accepted",
            static_cast<double>(netMetrics.connections_accepted.load(std::memory_order_relaxed)));
        gm.setGauge("cgs_rpc_net_bytes_sent",
                    static_cast<double>(netMetrics.bytes_sent.load(std::memory_order_relaxed)));
        gm.setGauge("cgs_rpc_net_bytes_received",
                    static_cast<double>(netMetrics.bytes_received.load(std::memory_order_relaxed)));
        gm.setGauge("cgs_rpc_net_backpressure_rejections",
                    static_cast<double>(
                        netMetrics.backpressure_rejections.load(std::memory_order_relaxed)));
        gm.setGauge(
            "cgs_rpc_net_warnings_suppressed",
            static_cast<double>(netMetrics.warnings_suppressed.load(std::memory_order_relaxed)));
    }
};

bool isTransportFailureCode(ErrorCode ec) noexcept {
    return ec == ErrorCode::RpcUnavailable || ec == ErrorCode::Timeout ||
           ec == ErrorCode::ConnectionLost || ec == ErrorCode::NetworkError ||
           ec == ErrorCode::ConnectionFailed || ec == ErrorCode::NotConnected;
}

std::atomic<uint64_t> gCertSeq{1};

bool iequalsAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string sanitizeTag(std::string_view tag) {
    std::string out;
    out.reserve(tag.size());
    for (char c : tag) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') {
            out.push_back(c);
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) {
        out = "svc";
    }
    return out;
}

std::string findHeaderCaseInsensitive(
    const std::vector<std::pair<std::string, std::string>>& headers, std::string_view key) {
    for (const auto& [k, v] : headers) {
        if (iequalsAscii(k, key)) {
            return v;
        }
    }
    return {};
}

bool looksLikeW3cTraceparent(std::string_view tp) noexcept {
    // Expected format: "00-<32hex>-<16hex>-<2hex>" (55 chars)
    return tp.size() == 55 && tp[2] == '-' && tp[35] == '-' && tp[52] == '-';
}

kcenon::network::grpc::grpc_status_code mapErrorCodeToGrpcStatus(ErrorCode code) noexcept {
    using kcenon::network::grpc::grpc_status_code;
    switch (code) {
        case ErrorCode::Success:
            return grpc_status_code::ok;
        case ErrorCode::InvalidArgument:
        case ErrorCode::InvalidEmail:
        case ErrorCode::WeakPassword:
        case ErrorCode::InvalidUsername:
        case ErrorCode::InvalidRating:
        case ErrorCode::InvalidMessage:
        case ErrorCode::InvalidBinaryData:
        case ErrorCode::InvalidJsonData:
            return grpc_status_code::invalid_argument;
        case ErrorCode::NotFound:
        case ErrorCode::SessionNotFound:
        case ErrorCode::EntityNotFound:
        case ErrorCode::ComponentNotFound:
        case ErrorCode::MapInstanceNotFound:
        case ErrorCode::PlayerNotInWorld:
        case ErrorCode::PartyNotFound:
        case ErrorCode::NotInQueue:
        case ErrorCode::PlayerNotInParty:
        case ErrorCode::RouteNotFound:
            return grpc_status_code::not_found;
        case ErrorCode::AlreadyExists:
        case ErrorCode::UserAlreadyExists:
        case ErrorCode::PlayerAlreadyInWorld:
        case ErrorCode::AlreadyInQueue:
        case ErrorCode::PlayerAlreadyInParty:
            return grpc_status_code::already_exists;
        case ErrorCode::PermissionDenied:
        case ErrorCode::NotPartyLeader:
            return grpc_status_code::permission_denied;
        case ErrorCode::AuthenticationFailed:
        case ErrorCode::TokenExpired:
        case ErrorCode::InvalidToken:
        case ErrorCode::TokenRevoked:
        case ErrorCode::InvalidCredentials:
        case ErrorCode::RefreshTokenExpired:
        case ErrorCode::ClientNotAuthenticated:
            return grpc_status_code::unauthenticated;
        case ErrorCode::RateLimitExceeded:
        case ErrorCode::GatewayRateLimited:
        case ErrorCode::ConnectionLimitReached:
        case ErrorCode::QueueFull:
        case ErrorCode::PartyFull:
        case ErrorCode::InstanceFull:
        case ErrorCode::MapInstanceLimitReached:
        case ErrorCode::BackpressureSaturated:
        case ErrorCode::ConnectionPoolExhausted:
            return grpc_status_code::resource_exhausted;
        case ErrorCode::Timeout:
        case ErrorCode::RpcTimeout:
        case ErrorCode::ConnectionPoolTimeout:
        case ErrorCode::AuthTimeoutExpired:
            return grpc_status_code::deadline_exceeded;
        case ErrorCode::NotImplemented:
            return grpc_status_code::unimplemented;
        case ErrorCode::RpcUnavailable:
        case ErrorCode::NotConnected:
        case ErrorCode::PrimaryUnavailable:
        case ErrorCode::ReplicaUnavailable:
        case ErrorCode::NoServerAvailable:
        case ErrorCode::LobbyNotStarted:
        case ErrorCode::DBProxyNotStarted:
        case ErrorCode::GatewayNotStarted:
            return grpc_status_code::unavailable;
        default:
            return grpc_status_code::internal;
    }
}

ErrorCode mapGrpcStatusToErrorCode(kcenon::network::grpc::grpc_status_code status) noexcept {
    using kcenon::network::grpc::grpc_status_code;
    switch (status) {
        case grpc_status_code::ok:
            return ErrorCode::Success;
        case grpc_status_code::invalid_argument:
            return ErrorCode::InvalidArgument;
        case grpc_status_code::not_found:
            return ErrorCode::NotFound;
        case grpc_status_code::already_exists:
            return ErrorCode::AlreadyExists;
        case grpc_status_code::permission_denied:
            return ErrorCode::PermissionDenied;
        case grpc_status_code::unauthenticated:
            return ErrorCode::AuthenticationFailed;
        case grpc_status_code::resource_exhausted:
            return ErrorCode::RateLimitExceeded;
        case grpc_status_code::deadline_exceeded:
            return ErrorCode::RpcTimeout;
        case grpc_status_code::unimplemented:
            return ErrorCode::NotImplemented;
        case grpc_status_code::unavailable:
            return ErrorCode::RpcUnavailable;
        default:
            return ErrorCode::RpcError;
    }
}

ErrorCode mapNetworkTransportError(int netCode) noexcept {
    namespace ne = kcenon::network::error_code;
    if (netCode == ne::timed_out) {
        return ErrorCode::RpcTimeout;
    }
    if (netCode == ne::not_connected || netCode == ne::connection_refused ||
        netCode == ne::connection_closed) {
        return ErrorCode::RpcUnavailable;
    }
    return ErrorCode::RpcError;
}

kcenon::network::grpc::grpc_lb_policy toNetworkLbPolicy(RpcLoadBalancePolicy policy) noexcept {
    return (policy == RpcLoadBalancePolicy::PickFirst)
               ? kcenon::network::grpc::grpc_lb_policy::pick_first
               : kcenon::network::grpc::grpc_lb_policy::round_robin;
}

std::optional<ErrorCode> parseErrorCodeTrailer(
    const std::vector<std::pair<std::string, std::string>>& trailers,
    const std::vector<std::pair<std::string, std::string>>& metadata) {
    std::string raw = findHeaderCaseInsensitive(trailers, kErrorCodeTrailer);
    if (raw.empty()) {
        raw = findHeaderCaseInsensitive(metadata, kErrorCodeTrailer);
    }
    if (raw.empty()) {
        return std::nullopt;
    }
    int parsed = 0;
    const char* begin = raw.data();
    const char* end = raw.data() + raw.size();
    auto res = std::from_chars(begin, end, parsed);
    if (res.ec == std::errc{} && res.ptr == end && parsed < 0) {
        return static_cast<ErrorCode>(parsed);
    }
    return std::nullopt;
}

}  // namespace

// ── EphemeralTlsCerts ───────────────────────────────────────────────────────

EphemeralTlsCerts::~EphemeralTlsCerts() {
    cleanup();
}

EphemeralTlsCerts::EphemeralTlsCerts(EphemeralTlsCerts&& other) noexcept
    : certPath(std::move(other.certPath)), keyPath(std::move(other.keyPath)) {
    other.certPath.clear();
    other.keyPath.clear();
}

EphemeralTlsCerts& EphemeralTlsCerts::operator=(EphemeralTlsCerts&& other) noexcept {
    if (this != &other) {
        cleanup();
        certPath = std::move(other.certPath);
        keyPath = std::move(other.keyPath);
        other.certPath.clear();
        other.keyPath.clear();
    }
    return *this;
}

void EphemeralTlsCerts::cleanup() noexcept {
    if (!certPath.empty()) {
        std::remove(certPath.c_str());
        certPath.clear();
    }
    if (!keyPath.empty()) {
        std::remove(keyPath.c_str());
        keyPath.clear();
    }
}

GameResult<EphemeralTlsCerts> generateSelfSignedTlsCerts(std::string_view tag) {
    EVP_PKEY* pkey = ::EVP_RSA_gen(2048);
    if (pkey == nullptr) {
        return GameResult<EphemeralTlsCerts>::err(
            makeError(ErrorCode::TlsCertificateInvalid, "EVP_RSA_gen(2048) failed"));
    }

    X509* x509 = ::X509_new();
    if (x509 == nullptr) {
        ::EVP_PKEY_free(pkey);
        return GameResult<EphemeralTlsCerts>::err(
            makeError(ErrorCode::TlsCertificateInvalid, "X509_new failed"));
    }

    ::X509_set_version(x509, 2);
    ::ASN1_INTEGER_set(::X509_get_serialNumber(x509), 1);
    ::X509_gmtime_adj(::X509_get_notBefore(x509), -60);
    ::X509_gmtime_adj(::X509_get_notAfter(x509), 86400);
    ::X509_set_pubkey(x509, pkey);

    X509_NAME* name = ::X509_NAME_new();
    if (name != nullptr) {
        ::X509_NAME_add_entry_by_txt(name,
                                     "CN",
                                     MBSTRING_ASC,
                                     reinterpret_cast<const unsigned char*>("localhost"),
                                     -1,
                                     -1,
                                     0);
        ::X509_set_subject_name(x509, name);
        ::X509_set_issuer_name(x509, name);
        ::X509_NAME_free(name);
    }

    X509V3_CTX ctx{};
    X509V3_set_ctx_nodb(&ctx);
    ::X509V3_set_ctx(&ctx, x509, x509, nullptr, nullptr, 0);
    X509_EXTENSION* san =
        ::X509V3_EXT_conf_nid(nullptr, &ctx, NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1");
    if (san != nullptr) {
        ::X509_add_ext(x509, san, -1);
        ::X509_EXTENSION_free(san);
    }

    if (::X509_sign(x509, pkey, ::EVP_sha256()) == 0) {
        ::X509_free(x509);
        ::EVP_PKEY_free(pkey);
        return GameResult<EphemeralTlsCerts>::err(
            makeError(ErrorCode::TlsCertificateInvalid, "X509_sign failed"));
    }

    const auto seq = gCertSeq.fetch_add(1, std::memory_order_relaxed);
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
#if defined(_WIN32)
    const int pid = ::_getpid();
#else
    const int pid = static_cast<int>(::getpid());
#endif
    const auto baseDir = std::filesystem::temp_directory_path();
    const std::string suffix = sanitizeTag(tag) + "_" + std::to_string(pid) + "_" +
                               std::to_string(seq) + "_" + std::to_string(ts);

    const std::string certPath = (baseDir / ("cgs_tls_cert_" + suffix + ".pem")).string();
    const std::string keyPath = (baseDir / ("cgs_tls_key_" + suffix + ".pem")).string();

    bool wroteCert = false;
    if (FILE* cf = std::fopen(certPath.c_str(), "wb")) {
        wroteCert = (::PEM_write_X509(cf, x509) == 1);
        std::fclose(cf);
    }

    bool wroteKey = false;
    if (FILE* kf = std::fopen(keyPath.c_str(), "wb")) {
        wroteKey = (::PEM_write_PrivateKey(kf, pkey, nullptr, nullptr, 0, nullptr, nullptr) == 1);
        std::fclose(kf);
    }

    ::X509_free(x509);
    ::EVP_PKEY_free(pkey);

    if (!wroteCert || !wroteKey) {
        std::remove(certPath.c_str());
        std::remove(keyPath.c_str());
        return GameResult<EphemeralTlsCerts>::err(
            makeError(ErrorCode::TlsCertificateInvalid, "failed to write ephemeral TLS files"));
    }

    return GameResult<EphemeralTlsCerts>::ok(EphemeralTlsCerts(certPath, keyPath));
}

// ── parseRpcEndpoint ────────────────────────────────────────────────────────

std::optional<RpcEndpoint> parseRpcEndpoint(std::string_view raw) {
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front()))) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back()))) {
        raw.remove_suffix(1);
    }
    if (raw.empty()) {
        return std::nullopt;
    }

    if (auto schemePos = raw.find("://"); schemePos != std::string_view::npos) {
        raw.remove_prefix(schemePos + 3);
    }
    if (auto slashPos = raw.find('/'); slashPos != std::string_view::npos) {
        raw = raw.substr(0, slashPos);
    }

    std::string host;
    std::string_view portView;
    if (!raw.empty() && raw.front() == '[') {
        auto closeBracket = raw.find(']');
        if (closeBracket == std::string_view::npos || closeBracket + 2 > raw.size() ||
            raw[closeBracket + 1] != ':') {
            return std::nullopt;
        }
        host = std::string(raw.substr(1, closeBracket - 1));
        portView = raw.substr(closeBracket + 2);
    } else {
        auto colon = raw.rfind(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 >= raw.size()) {
            return std::nullopt;
        }
        host = std::string(raw.substr(0, colon));
        portView = raw.substr(colon + 1);
    }

    uint32_t portNum = 0;
    auto res = std::from_chars(portView.data(), portView.data() + portView.size(), portNum);
    if (res.ec != std::errc{} || res.ptr != portView.data() + portView.size() || portNum == 0 ||
        portNum > 65535) {
        return std::nullopt;
    }

    RpcEndpoint ep;
    ep.host = std::move(host);
    ep.port = static_cast<uint16_t>(portNum);
    return ep;
}

// ── ServiceRpcServer ────────────────────────────────────────────────────────

struct ServiceRpcServer::Impl {
    ServiceRpcServerConfig config;
    std::optional<EphemeralTlsCerts> ephemeralCerts;
    std::string activeCertPath;
    std::string activeKeyPath;

    mutable std::mutex mu;
    std::unordered_map<std::string, RpcUnaryHandler> handlers;
    std::unordered_map<std::string, RpcServerStreamHandler> streamHandlers;
    std::vector<RpcInterceptor> customInterceptors;
    NetworkObservabilityBridge obs;
    std::unique_ptr<kcenon::network::core::grpc_server> server;

    std::atomic<uint64_t> requestCount{0};
    std::atomic<uint64_t> tracedRequestCount{0};
    std::atomic<uint64_t> interceptorCalls{0};

    kcenon::network::grpc::interceptor_t makeServerInterceptor() {
        return [this](const std::string& fullMethod,
                      const std::vector<std::pair<std::string, std::string>>& metadata)
                   -> kcenon::network::grpc::grpc_status {
            interceptorCalls.fetch_add(1, std::memory_order_relaxed);
            GameMetrics::instance().incrementCounter("cgs_rpc_interceptor_calls_total");

            std::vector<RpcInterceptor> custom;
            {
                std::lock_guard<std::mutex> lk(mu);
                custom = customInterceptors;
            }
            for (const auto& fn : custom) {
                if (!fn) {
                    continue;
                }
                auto res = fn(fullMethod, metadata);
                if (res.is_err()) {
                    const auto ec = cgs::foundation::errorCode(res.error());
                    return kcenon::network::grpc::grpc_status{mapErrorCodeToGrpcStatus(ec),
                                                              res.error().message};
                }
            }
            return kcenon::network::grpc::grpc_status{kcenon::network::grpc::grpc_status_code::ok,
                                                      ""};
        };
    }

    template <typename RespT>
    bool beginServerCall(const std::string& method,
                         const kcenon::network::grpc::grpc_request& req,
                         kcenon::container::value_container& reqVc,
                         RpcCallContext& ctx,
                         cgs::foundation::TraceSpan& spanOut,
                         RespT& errorResp) {
        using kcenon::network::grpc::grpc_status_code;

        requestCount.fetch_add(1, std::memory_order_relaxed);
        GameMetrics::instance().incrementCounter("cgs_rpc_server_requests_total");

        const std::string incomingTp = findHeaderCaseInsensitive(req.metadata, kTraceparentHeader);
        if (looksLikeW3cTraceparent(incomingTp)) {
            tracedRequestCount.fetch_add(1, std::memory_order_relaxed);
            GameMetrics::instance().incrementCounter("cgs_rpc_traced_requests_total");
            spanOut = GameMetrics::instance().startSpanFromTraceparent(incomingTp,
                                                                       "rpc.server:" + method);
        } else {
            spanOut = GameMetrics::instance().startSpan("rpc.server:" + method);
        }

        if (!req.payload.empty()) {
            auto dec = reqVc.deserialize(
                std::span<const uint8_t>(req.payload.data(), req.payload.size()),
                kcenon::container::value_container::serialization_format::msgpack);
            if (dec.is_err()) {
                setGrpcErrorResponse(errorResp,
                                     grpc_status_code::invalid_argument,
                                     "failed to decode MessagePack RPC payload",
                                     ErrorCode::InvalidBinaryData);
                return false;
            }
        }

        ctx.fullMethod = method;
        ctx.traceparent = spanOut.traceparent();
        ctx.traceId = spanOut.traceId;
        ctx.spanId = spanOut.spanId;
        return true;
    }

    kcenon::network::grpc::unary_handler_t wrapHandler(std::string method,
                                                       RpcUnaryHandler handler) {
        return [this, method = std::move(method), fn = std::move(handler)](
                   const kcenon::network::grpc::grpc_request& req)
                   -> kcenon::network::grpc::grpc_response {
            using kcenon::network::grpc::grpc_response;
            using kcenon::network::grpc::grpc_status;
            using kcenon::network::grpc::grpc_status_code;

            grpc_response resp{};
            kcenon::container::value_container reqVc;
            RpcCallContext ctx;
            cgs::foundation::TraceSpan span;
            const auto startTp = std::chrono::steady_clock::now();
            struct SpanFinisher {
                cgs::foundation::TraceSpan& ref;
                std::chrono::steady_clock::time_point startTp;
                const NetworkObservabilityBridge* obsPtr;
                ~SpanFinisher() {
                    if (!ref.traceId.empty()) {
                        GameMetrics::instance().endSpan(ref);
                    }
                    const double elapsedMs = std::chrono::duration<double, std::milli>(
                                                 std::chrono::steady_clock::now() - startTp)
                                                 .count();
                    GameMetrics::instance().recordHistogram("cgs_rpc_server_duration_ms",
                                                            elapsedMs);
                    if (obsPtr) {
                        obsPtr->exportGauges();
                    }
                }
            } spanGuard{span, startTp, &obs};

            if (!beginServerCall(method, req, reqVc, ctx, span, resp)) {
                return resp;
            }

            CorrelationScope corrScope(span.traceId, span.spanId);
            auto result = fn(ctx, reqVc);

            if (!ctx.traceparent.empty()) {
                resp.metadata.emplace_back(std::string(kTraceparentHeader), ctx.traceparent);
            }

            if (result.is_err()) {
                const auto ec = cgs::foundation::errorCode(result.error());
                setGrpcErrorResponse(
                    resp, mapErrorCodeToGrpcStatus(ec), result.error().message, ec);
                return resp;
            }

            auto enc = result.value().serialize(
                kcenon::container::value_container::serialization_format::msgpack);
            if (enc.is_err()) {
                setGrpcErrorResponse(resp,
                                     grpc_status_code::internal,
                                     "failed to serialize MessagePack RPC response",
                                     ErrorCode::SerializationError);
                return resp;
            }

            resp.status = grpc_status{grpc_status_code::ok, ""};
            resp.payload = std::move(enc).value();
            return resp;
        };
    }

    kcenon::network::grpc::server_streaming_handler_t wrapStreamHandler(
        std::string method, RpcServerStreamHandler handler) {
        return [this, method = std::move(method), fn = std::move(handler)](
                   const kcenon::network::grpc::grpc_request& req)
                   -> kcenon::network::grpc::grpc_stream_response {
            using kcenon::network::grpc::grpc_status;
            using kcenon::network::grpc::grpc_status_code;
            using kcenon::network::grpc::grpc_stream_response;

            grpc_stream_response resp{};
            kcenon::container::value_container reqVc;
            RpcCallContext ctx;
            cgs::foundation::TraceSpan span;
            const auto startTp = std::chrono::steady_clock::now();
            struct SpanFinisher {
                cgs::foundation::TraceSpan& ref;
                std::chrono::steady_clock::time_point startTp;
                const NetworkObservabilityBridge* obsPtr;
                ~SpanFinisher() {
                    if (!ref.traceId.empty()) {
                        GameMetrics::instance().endSpan(ref);
                    }
                    const double elapsedMs = std::chrono::duration<double, std::milli>(
                                                 std::chrono::steady_clock::now() - startTp)
                                                 .count();
                    GameMetrics::instance().recordHistogram("cgs_rpc_server_duration_ms",
                                                            elapsedMs);
                    if (obsPtr) {
                        obsPtr->exportGauges();
                    }
                }
            } spanGuard{span, startTp, &obs};

            if (!beginServerCall(method, req, reqVc, ctx, span, resp)) {
                return resp;
            }

            CorrelationScope corrScope(span.traceId, span.spanId);
            auto result = fn(ctx, reqVc);

            if (!ctx.traceparent.empty()) {
                resp.metadata.emplace_back(std::string(kTraceparentHeader), ctx.traceparent);
            }

            if (result.is_err()) {
                const auto ec = cgs::foundation::errorCode(result.error());
                setGrpcErrorResponse(
                    resp, mapErrorCodeToGrpcStatus(ec), result.error().message, ec);
                return resp;
            }

            resp.messages.reserve(result.value().size());
            for (const auto& frameVc : result.value()) {
                auto enc = frameVc.serialize(
                    kcenon::container::value_container::serialization_format::msgpack);
                if (enc.is_err()) {
                    setGrpcErrorResponse(resp,
                                         grpc_status_code::internal,
                                         "failed to serialize MessagePack stream frame",
                                         ErrorCode::SerializationError);
                    resp.messages.clear();
                    return resp;
                }
                resp.messages.push_back(std::move(enc).value());
            }

            resp.status = grpc_status{grpc_status_code::ok, ""};
            return resp;
        };
    }
};

ServiceRpcServer::ServiceRpcServer(ServiceRpcServerConfig config)
    : impl_(std::make_unique<Impl>()) {
    impl_->config = std::move(config);
    impl_->obs.resetLogRateLimit(impl_->config.logRateLimitInterval);
}

ServiceRpcServer::~ServiceRpcServer() {
    stop();
}

void ServiceRpcServer::registerUnary(std::string fullMethod, RpcUnaryHandler handler) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->handlers[fullMethod] = handler;
    if (impl_->server) {
        impl_->server->register_unary(fullMethod,
                                      impl_->wrapHandler(fullMethod, std::move(handler)));
    }
}

void ServiceRpcServer::registerServerStreaming(std::string fullMethod,
                                               RpcServerStreamHandler handler) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->streamHandlers[fullMethod] = handler;
    if (impl_->server) {
        impl_->server->register_server_streaming(
            fullMethod, impl_->wrapStreamHandler(fullMethod, std::move(handler)));
    }
}

void ServiceRpcServer::addInterceptor(RpcInterceptor interceptor) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->customInterceptors.push_back(std::move(interceptor));
}

GameResult<void> ServiceRpcServer::start() {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->server && impl_->server->is_running()) {
        return GameResult<void>::err(
            makeError(ErrorCode::AlreadyExists, "gRPC server is already running"));
    }

    impl_->activeCertPath = impl_->config.tls.certPath;
    impl_->activeKeyPath = impl_->config.tls.keyPath;

    if (impl_->activeCertPath.empty() && impl_->activeKeyPath.empty()) {
        if (!impl_->config.tls.autoGenerateSelfSigned) {
            return GameResult<void>::err(
                makeError(ErrorCode::TlsCertificateInvalid,
                          "gRPC server requires TLS certPath and keyPath (ADR-028)"));
        }
        auto certsRes = generateSelfSignedTlsCerts(impl_->config.serviceName);
        if (certsRes.is_err()) {
            return GameResult<void>::err(certsRes.error());
        }
        impl_->ephemeralCerts.emplace(std::move(certsRes).value());
        impl_->activeCertPath = impl_->ephemeralCerts->certPath;
        impl_->activeKeyPath = impl_->ephemeralCerts->keyPath;
    } else if (impl_->activeCertPath.empty() || impl_->activeKeyPath.empty()) {
        return GameResult<void>::err(
            makeError(ErrorCode::TlsCertificateInvalid,
                      "gRPC server TLS requires both certPath and keyPath"));
    }

    kcenon::network::core::grpc_server::config cfg{};
    cfg.server_id = impl_->config.serviceName;
    cfg.bind_address = impl_->config.bindAddress.empty() ? "0.0.0.0" : impl_->config.bindAddress;
    cfg.port = impl_->config.port;
    cfg.max_message_bytes = impl_->config.maxMessageBytes;
    cfg.enable_gzip_compression = impl_->config.enableGzipCompression;

    kcenon::network::tls_policy_config pol{};
    pol.cert_chain_path = impl_->activeCertPath;
    pol.private_key_path = impl_->activeKeyPath;
    // Only set ca_bundle_path on servers when mTLS is explicitly enabled.
    if (impl_->config.tls.verifyPeer) {
        if (impl_->config.tls.caPath.empty()) {
            return GameResult<void>::err(
                makeError(ErrorCode::TlsCertificateInvalid,
                          "gRPC server mutual TLS requires tls.caPath when verifyPeer is true"));
        }
        pol.ca_bundle_path = impl_->config.tls.caPath;
    }
    cfg.security = kcenon::network::transport_security::tls_strict(pol);

    GameMetrics::instance().registerHistogram("cgs_rpc_server_duration_ms",
                                              cgs::foundation::HistogramBuckets::defaultDuration());

    auto server = std::make_unique<kcenon::network::core::grpc_server>(
        std::move(cfg), nullptr, &impl_->obs.netMetrics, impl_->obs.netLogger.get());
    server->add_interceptor(impl_->makeServerInterceptor());
    for (const auto& [method, handler] : impl_->handlers) {
        server->register_unary(method, impl_->wrapHandler(method, handler));
    }
    for (const auto& [method, handler] : impl_->streamHandlers) {
        server->register_server_streaming(method, impl_->wrapStreamHandler(method, handler));
    }

    server->enable_health_service();
    server->set_service_health("", kcenon::network::grpc::grpc_health_status::serving);
    if (!impl_->config.serviceName.empty()) {
        server->set_service_health(impl_->config.serviceName,
                                   kcenon::network::grpc::grpc_health_status::serving);
    }
    server->enable_reflection_service();

    auto startRes = server->start(impl_->config.port);
    if (startRes.is_err()) {
        return GameResult<void>::err(makeError(ErrorCode::ListenFailed,
                                               "failed to start gRPC server " +
                                                   impl_->config.serviceName + ": " +
                                                   startRes.error().message));
    }

    impl_->server = std::move(server);
    return GameResult<void>::ok(std::monostate{});
}

void ServiceRpcServer::stop() {
    std::unique_ptr<kcenon::network::core::grpc_server> toStop;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        if (impl_->server) {
            impl_->server->set_service_health(
                "", kcenon::network::grpc::grpc_health_status::not_serving);
            if (!impl_->config.serviceName.empty()) {
                impl_->server->set_service_health(
                    impl_->config.serviceName,
                    kcenon::network::grpc::grpc_health_status::not_serving);
            }
            toStop = std::move(impl_->server);
        }
    }
    if (toStop) {
        (void)toStop->stop();
    }
}

bool ServiceRpcServer::isRunning() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->server && impl_->server->is_running();
}

uint16_t ServiceRpcServer::boundPort() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->server ? impl_->server->bound_port() : 0;
}

const std::string& ServiceRpcServer::activeCertPath() const noexcept {
    return impl_->activeCertPath;
}

void ServiceRpcServer::setServing(bool serving) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->server) {
        return;
    }
    const auto st = serving ? kcenon::network::grpc::grpc_health_status::serving
                            : kcenon::network::grpc::grpc_health_status::not_serving;
    impl_->server->set_service_health("", st);
    if (!impl_->config.serviceName.empty()) {
        impl_->server->set_service_health(impl_->config.serviceName, st);
    }
}

uint64_t ServiceRpcServer::requestCount() const noexcept {
    return impl_->requestCount.load(std::memory_order_relaxed);
}

uint64_t ServiceRpcServer::tracedRequestCount() const noexcept {
    return impl_->tracedRequestCount.load(std::memory_order_relaxed);
}

uint64_t ServiceRpcServer::interceptorCallCount() const noexcept {
    return impl_->interceptorCalls.load(std::memory_order_relaxed);
}

// ── ServiceRpcClient ────────────────────────────────────────────────────────

struct ServiceRpcClient::Impl {
    ServiceRpcClientConfig config;
    mutable std::mutex connectMu;
    NetworkObservabilityBridge obs;
    std::unique_ptr<kcenon::common::resilience::circuit_breaker> breaker;
    std::unique_ptr<kcenon::network::core::grpc_client> client;

    void initBreakerLocked() {
        kcenon::common::resilience::circuit_breaker_config cbCfg{};
        cbCfg.failure_threshold = std::max<std::size_t>(1, config.circuitFailureThreshold);
        cbCfg.success_threshold = std::max<std::size_t>(1, config.circuitSuccessThreshold);
        cbCfg.timeout = config.circuitResetTimeout;
        breaker = std::make_unique<kcenon::common::resilience::circuit_breaker>(cbCfg);
    }

    [[nodiscard]] bool allowRequest() {
        if (!config.enableCircuitBreaker || !breaker) {
            return true;
        }
        return breaker->allow_request();
    }

    void recordTransportFailure() {
        if (config.enableCircuitBreaker && breaker) {
            const auto prevState = breaker->get_state();
            breaker->record_failure();
            if (prevState != kcenon::common::resilience::circuit_state::OPEN &&
                breaker->get_state() == kcenon::common::resilience::circuit_state::OPEN) {
                GameMetrics::instance().incrementCounter("cgs_rpc_circuit_trips_total");
            }
        }
    }

    void tripBreakerOnUnhealthy() {
        if (!config.enableCircuitBreaker || !breaker) {
            return;
        }
        const auto prevState = breaker->get_state();
        for (std::size_t i = 0;
             i < std::max<std::size_t>(1, config.circuitFailureThreshold) &&
             breaker->get_state() != kcenon::common::resilience::circuit_state::OPEN;
             ++i) {
            breaker->record_failure();
        }
        if (prevState != kcenon::common::resilience::circuit_state::OPEN &&
            breaker->get_state() == kcenon::common::resilience::circuit_state::OPEN) {
            GameMetrics::instance().incrementCounter("cgs_rpc_circuit_trips_total");
        }
    }

    void recordSuccess() {
        if (config.enableCircuitBreaker && breaker) {
            breaker->record_success();
        }
    }

    void ensureClientCreatedLocked() {
        if (client) {
            return;
        }
        kcenon::network::core::grpc_client::config cfg{};
        cfg.client_id = config.clientId;
        cfg.timeout = config.timeout;
        cfg.max_message_bytes = config.maxMessageBytes;
        cfg.auto_reconnect = config.autoReconnect;
        cfg.lb_policy = toNetworkLbPolicy(config.lbPolicy);
        cfg.compression = config.enableGzipCompression
                              ? kcenon::network::grpc::grpc_compression::gzip
                              : kcenon::network::grpc::grpc_compression::identity;

        kcenon::network::tls_policy_config pol{};
        if (!config.tls.serverName.empty()) {
            pol.server_name = config.tls.serverName;
        } else if (!config.endpoints.empty() && !config.endpoints.front().host.empty() &&
                   config.endpoints.front().host != "127.0.0.1" &&
                   config.endpoints.front().host != "::1") {
            pol.server_name = config.endpoints.front().host;
        } else {
            pol.server_name = "localhost";
        }
        if (!config.tls.certPath.empty() && !config.tls.keyPath.empty()) {
            pol.cert_chain_path = config.tls.certPath;
            pol.private_key_path = config.tls.keyPath;
        }
        if (!config.tls.caPath.empty()) {
            pol.ca_bundle_path = config.tls.caPath;
            cfg.security = kcenon::network::transport_security::tls_strict(pol);
        } else {
            cfg.security = kcenon::network::transport_security::insecure_no_verification(pol);
        }

        if (!config.endpoints.empty()) {
            cfg.host = config.endpoints.front().host;
            cfg.port = config.endpoints.front().port;
            for (const auto& ep : config.endpoints) {
                cfg.endpoints.emplace_back(ep.host, ep.port);
            }
        }

        client = std::make_unique<kcenon::network::core::grpc_client>(
            std::move(cfg), nullptr, &obs.netMetrics, obs.netLogger.get());
        client->set_lb_policy(toNetworkLbPolicy(config.lbPolicy));
    }

    GameResult<void> connectLocked() {
        if (config.endpoints.empty()) {
            return GameResult<void>::err(
                makeError(ErrorCode::InvalidArgument, "gRPC client has no configured endpoints"));
        }
        ensureClientCreatedLocked();

        std::vector<std::pair<std::string, uint16_t>> eps;
        eps.reserve(config.endpoints.size());
        for (const auto& ep : config.endpoints) {
            eps.emplace_back(ep.host, ep.port);
        }

        auto res = client->connect_endpoints(std::move(eps));
        if (res.is_err()) {
            return GameResult<void>::err(makeError(
                mapNetworkTransportError(res.error().code),
                "failed to connect gRPC client " + config.clientId + ": " + res.error().message));
        }
        return GameResult<void>::ok(std::monostate{});
    }

    GameResult<kcenon::network::core::grpc_client*> ensureConnectedClient() {
        std::lock_guard<std::mutex> lock(connectMu);
        if (!client || !client->is_connected()) {
            if (!config.autoReconnect) {
                return GameResult<kcenon::network::core::grpc_client*>::err(
                    makeError(ErrorCode::RpcUnavailable, "gRPC client is not connected"));
            }
            auto connRes = connectLocked();
            if (connRes.is_err()) {
                return GameResult<kcenon::network::core::grpc_client*>::err(connRes.error());
            }
        }
        return GameResult<kcenon::network::core::grpc_client*>::ok(client.get());
    }
};

ServiceRpcClient::ServiceRpcClient(ServiceRpcClientConfig config)
    : impl_(std::make_unique<Impl>()) {
    impl_->config = std::move(config);
    impl_->initBreakerLocked();
}

ServiceRpcClient::~ServiceRpcClient() {
    disconnect();
}

GameResult<void> ServiceRpcClient::connect() {
    std::lock_guard<std::mutex> lock(impl_->connectMu);
    return impl_->connectLocked();
}

void ServiceRpcClient::disconnect() {
    std::lock_guard<std::mutex> lock(impl_->connectMu);
    if (impl_->client) {
        (void)impl_->client->disconnect();
    }
}

bool ServiceRpcClient::isConnected() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->connectMu);
    return impl_->client && impl_->client->is_connected();
}

GameResult<bool> ServiceRpcClient::checkHealth(std::string_view serviceName) const {
    kcenon::network::core::grpc_client* rawClient = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->connectMu);
        if (!impl_->client || !impl_->client->is_connected()) {
            return GameResult<bool>::err(
                makeError(ErrorCode::RpcUnavailable, "gRPC client is not connected"));
        }
        rawClient = impl_->client.get();
    }

    auto res = rawClient->check_health(std::string(serviceName));
    if (res.is_err()) {
        return GameResult<bool>::err(
            makeError(mapNetworkTransportError(res.error().code), res.error().message));
    }
    return GameResult<bool>::ok(res.value() == kcenon::network::grpc::grpc_health_status::serving);
}

std::size_t ServiceRpcClient::refreshEndpointHealth(std::string_view serviceName) {
    kcenon::network::core::grpc_client* rawClient = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->connectMu);
        if (!impl_->client || !impl_->client->is_connected()) {
            impl_->tripBreakerOnUnhealthy();
            return 0;
        }
        rawClient = impl_->client.get();
    }

    const std::size_t healthy = rawClient->refresh_endpoint_health(std::string(serviceName));
    if (healthy == 0) {
        impl_->tripBreakerOnUnhealthy();
    } else if (impl_->breaker &&
               impl_->breaker->get_state() != kcenon::common::resilience::circuit_state::CLOSED) {
        std::lock_guard<std::mutex> lock(impl_->connectMu);
        impl_->initBreakerLocked();
    } else {
        impl_->recordSuccess();
    }
    return healthy;
}

RpcCircuitState ServiceRpcClient::circuitState() const noexcept {
    if (!impl_->breaker) {
        return RpcCircuitState::Closed;
    }
    switch (impl_->breaker->get_state()) {
        case kcenon::common::resilience::circuit_state::OPEN:
            return RpcCircuitState::Open;
        case kcenon::common::resilience::circuit_state::HALF_OPEN:
            return RpcCircuitState::HalfOpen;
        case kcenon::common::resilience::circuit_state::CLOSED:
        default:
            return RpcCircuitState::Closed;
    }
}

void ServiceRpcClient::resetCircuitBreaker() {
    std::lock_guard<std::mutex> lock(impl_->connectMu);
    impl_->initBreakerLocked();
}

GameResult<kcenon::container::value_container> ServiceRpcClient::callUnary(
    const std::string& fullMethod, const kcenon::container::value_container& request) {
    if (!impl_->allowRequest()) {
        return GameResult<kcenon::container::value_container>::err(
            makeError(ErrorCode::RpcUnavailable, "gRPC circuit breaker open for " + fullMethod));
    }

    auto clientRes = impl_->ensureConnectedClient();
    if (clientRes.is_err()) {
        impl_->recordTransportFailure();
        return GameResult<kcenon::container::value_container>::err(clientRes.error());
    }

    auto encoded =
        request.serialize(kcenon::container::value_container::serialization_format::msgpack);
    if (encoded.is_err()) {
        return GameResult<kcenon::container::value_container>::err(
            makeError(ErrorCode::SerializationError, "failed to serialize gRPC request"));
    }

    auto span = GameMetrics::instance().startSpan("rpc.client:" + fullMethod);
    struct SpanFinisher {
        cgs::foundation::TraceSpan& ref;
        ~SpanFinisher() { GameMetrics::instance().endSpan(ref); }
    } spanGuard{span};

    std::vector<std::pair<std::string, std::string>> metadata;
    if (auto tp = span.traceparent(); !tp.empty()) {
        metadata.emplace_back(std::string(kTraceparentHeader), std::move(tp));
    }

    GameMetrics::instance().incrementCounter("cgs_rpc_client_requests_total");
    auto rpcRes = clientRes.value()->call_unary(fullMethod, encoded.value(), metadata);
    impl_->obs.exportGauges();
    if (rpcRes.is_err()) {
        const ErrorCode ec = mapNetworkTransportError(rpcRes.error().code);
        if (isTransportFailureCode(ec)) {
            impl_->recordTransportFailure();
        }
        return GameResult<kcenon::container::value_container>::err(
            makeError(ec, fullMethod + ": " + rpcRes.error().message));
    }

    const auto& resp = rpcRes.value();
    if (!resp.status.ok()) {
        const auto exactCode = parseErrorCodeTrailer(resp.trailers, resp.metadata);
        const ErrorCode ec = exactCode.value_or(mapGrpcStatusToErrorCode(resp.status.code));
        if (!exactCode.has_value() && isTransportFailureCode(ec)) {
            impl_->recordTransportFailure();
        } else {
            impl_->recordSuccess();
        }
        return GameResult<kcenon::container::value_container>::err(makeError(
            ec, resp.status.message.empty() ? fullMethod + " failed" : resp.status.message));
    }

    impl_->recordSuccess();
    kcenon::container::value_container outVc;
    if (!resp.payload.empty()) {
        auto dec =
            outVc.deserialize(std::span<const uint8_t>(resp.payload.data(), resp.payload.size()),
                              kcenon::container::value_container::serialization_format::msgpack);
        if (dec.is_err()) {
            return GameResult<kcenon::container::value_container>::err(
                makeError(ErrorCode::InvalidBinaryData,
                          "failed to decode MessagePack RPC response for " + fullMethod));
        }
    }

    return GameResult<kcenon::container::value_container>::ok(std::move(outVc));
}

GameResult<std::vector<kcenon::container::value_container>> ServiceRpcClient::callServerStreaming(
    const std::string& fullMethod, const kcenon::container::value_container& request) {
    if (!impl_->allowRequest()) {
        return GameResult<std::vector<kcenon::container::value_container>>::err(
            makeError(ErrorCode::RpcUnavailable, "gRPC circuit breaker open for " + fullMethod));
    }

    auto clientRes = impl_->ensureConnectedClient();
    if (clientRes.is_err()) {
        impl_->recordTransportFailure();
        return GameResult<std::vector<kcenon::container::value_container>>::err(clientRes.error());
    }

    auto encoded =
        request.serialize(kcenon::container::value_container::serialization_format::msgpack);
    if (encoded.is_err()) {
        return GameResult<std::vector<kcenon::container::value_container>>::err(
            makeError(ErrorCode::SerializationError, "failed to serialize gRPC request"));
    }

    auto span = GameMetrics::instance().startSpan("rpc.stream:" + fullMethod);
    struct SpanFinisher {
        cgs::foundation::TraceSpan& ref;
        ~SpanFinisher() { GameMetrics::instance().endSpan(ref); }
    } spanGuard{span};

    std::vector<std::pair<std::string, std::string>> metadata;
    if (auto tp = span.traceparent(); !tp.empty()) {
        metadata.emplace_back(std::string(kTraceparentHeader), std::move(tp));
    }

    GameMetrics::instance().incrementCounter("cgs_rpc_client_requests_total");
    auto rpcRes = clientRes.value()->call_server_streaming(fullMethod, encoded.value(), metadata);
    impl_->obs.exportGauges();
    if (rpcRes.is_err()) {
        const ErrorCode ec = mapNetworkTransportError(rpcRes.error().code);
        if (isTransportFailureCode(ec)) {
            impl_->recordTransportFailure();
        }
        return GameResult<std::vector<kcenon::container::value_container>>::err(
            makeError(ec, fullMethod + ": " + rpcRes.error().message));
    }

    const auto& resp = rpcRes.value();
    if (!resp.status.ok()) {
        const auto exactCode = parseErrorCodeTrailer(resp.trailers, resp.metadata);
        const ErrorCode ec = exactCode.value_or(mapGrpcStatusToErrorCode(resp.status.code));
        if (!exactCode.has_value() && isTransportFailureCode(ec)) {
            impl_->recordTransportFailure();
        } else {
            impl_->recordSuccess();
        }
        return GameResult<std::vector<kcenon::container::value_container>>::err(makeError(
            ec, resp.status.message.empty() ? fullMethod + " failed" : resp.status.message));
    }

    impl_->recordSuccess();

    std::vector<kcenon::container::value_container> frames;
    frames.reserve(resp.messages.size());
    for (const auto& bytes : resp.messages) {
        kcenon::container::value_container vc;
        if (!bytes.empty()) {
            auto dec =
                vc.deserialize(std::span<const uint8_t>(bytes.data(), bytes.size()),
                               kcenon::container::value_container::serialization_format::msgpack);
            if (dec.is_err()) {
                return GameResult<std::vector<kcenon::container::value_container>>::err(
                    makeError(ErrorCode::InvalidBinaryData,
                              "failed to decode MessagePack stream frame for " + fullMethod));
            }
        }
        frames.push_back(std::move(vc));
    }

    return GameResult<std::vector<kcenon::container::value_container>>::ok(std::move(frames));
}

// ── PushStreamQueue ─────────────────────────────────────────────────────────

PushStreamQueue::PushStreamQueue(std::size_t maxQueueSize)
    : maxQueueSize_(maxQueueSize == 0 ? 1 : maxQueueSize) {}

bool PushStreamQueue::enqueue(ServerPushFrame frame) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopped_) {
            return false;
        }
        if (queue_.size() >= maxQueueSize_) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            GameMetrics::instance().incrementCounter("cgs_push_queue_dropped_total");
            return false;
        }
        queue_.push_back(std::move(frame));
    }
    cv_.notify_one();
    return true;
}

std::size_t PushStreamQueue::enqueueBatch(const ServerPushBatch& batch) {
    std::size_t accepted = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopped_) {
            return 0;
        }
        for (const auto& frame : batch.frames) {
            if (queue_.size() >= maxQueueSize_) {
                dropped_.fetch_add(1, std::memory_order_relaxed);
                GameMetrics::instance().incrementCounter("cgs_push_queue_dropped_total");
                continue;
            }
            queue_.push_back(frame);
            ++accepted;
        }
    }
    if (accepted > 0) {
        cv_.notify_all();
    }
    return accepted;
}

std::vector<ServerPushFrame> PushStreamQueue::drain(uint32_t maxFrames,
                                                    std::chrono::milliseconds waitTimeout) {
    const std::size_t limit = maxFrames == 0 ? 64u : static_cast<std::size_t>(maxFrames);
    std::unique_lock<std::mutex> lock(mu_);
    if (queue_.empty() && !stopped_ && waitTimeout.count() > 0) {
        cv_.wait_for(lock, waitTimeout, [this] { return stopped_ || !queue_.empty(); });
    }

    std::vector<ServerPushFrame> out;
    const std::size_t count = std::min(limit, queue_.size());
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        out.push_back(std::move(queue_.front()));
        queue_.pop_front();
    }
    return out;
}

void PushStreamQueue::stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopped_ = true;
    }
    cv_.notify_all();
}

void PushStreamQueue::reset() {
    std::lock_guard<std::mutex> lock(mu_);
    stopped_ = false;
}

std::size_t PushStreamQueue::pendingCount() const {
    std::lock_guard<std::mutex> lock(mu_);
    return queue_.size();
}

uint64_t PushStreamQueue::droppedCount() const noexcept {
    return dropped_.load(std::memory_order_relaxed);
}

// ── Shared Push-Stream RPC Helpers & GatewayPushService ─────────────────────

void registerPushStreamMethod(ServiceRpcServer& rpcServer,
                              std::string fullMethod,
                              PushStreamQueue& queue) {
    rpcServer.registerServerStreaming(
        std::move(fullMethod),
        [&queue](const RpcCallContext& ctx, const kcenon::container::value_container& req)
            -> GameResult<std::vector<kcenon::container::value_container>> {
            const uint32_t maxFrames = rpc_codec::getU32(req, "max_frames", 64);
            const uint32_t waitMs = std::min<uint32_t>(rpc_codec::getU32(req, "wait_ms", 50), 500);
            auto drained = queue.drain(maxFrames, std::chrono::milliseconds(waitMs));

            std::vector<kcenon::container::value_container> out;
            out.reserve(drained.size());
            for (auto& frame : drained) {
                if (frame.traceparent.empty() && !ctx.traceparent.empty()) {
                    frame.traceparent = ctx.traceparent;
                }
                kcenon::container::value_container vc;
                rpc_codec::encodePushFrame(vc, "", frame);
                out.push_back(std::move(vc));
            }
            return GameResult<std::vector<kcenon::container::value_container>>::ok(std::move(out));
        });
}

GameResult<std::vector<ServerPushFrame>> pullPushStreamMethod(
    ServiceRpcClient& rpcClient,
    const std::string& fullMethod,
    uint32_t maxFrames,
    std::chrono::milliseconds waitTimeout) {
    kcenon::container::value_container req;
    rpc_codec::setU32(req, "max_frames", maxFrames);
    const auto clampedWait = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::max<int64_t>(0, waitTimeout.count())), 0, 500);
    rpc_codec::setU32(req, "wait_ms", clampedWait);

    auto res = rpcClient.callServerStreaming(fullMethod, req);
    if (res.is_err()) {
        return GameResult<std::vector<ServerPushFrame>>::err(res.error());
    }

    std::vector<ServerPushFrame> frames;
    frames.reserve(res.value().size());
    for (const auto& vc : res.value()) {
        frames.push_back(rpc_codec::decodePushFrame(vc));
    }
    return GameResult<std::vector<ServerPushFrame>>::ok(std::move(frames));
}

GatewayPushServer::GatewayPushServer(PushBatchHandler handler, ServiceRpcServerConfig rpcConfig)
    : handler_(std::move(handler)), rpcServer_([&] {
          if (rpcConfig.serviceName.empty() || rpcConfig.serviceName == "cgs.service") {
              rpcConfig.serviceName = std::string(kServiceName);
          }
          return std::move(rpcConfig);
      }()) {
    rpcServer_.registerUnary(
        kMethodGatewayPushFrames,
        [this](const RpcCallContext& ctx, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!handler_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "gateway push handler unavailable"));
            }
            auto batch = rpc_codec::decodePushBatch(req);
            for (auto& frame : batch.frames) {
                if (frame.traceparent.empty() && !ctx.traceparent.empty()) {
                    frame.traceparent = ctx.traceparent;
                }
            }
            auto delivered = handler_(ctx, batch);
            if (delivered.is_err()) {
                return GameResult<kcenon::container::value_container>::err(delivered.error());
            }
            kcenon::container::value_container resp;
            rpc_codec::setU64(resp, "delivered_count", delivered.value());
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });
}

GatewayPushServer::~GatewayPushServer() {
    stop();
}

GameResult<void> GatewayPushServer::start() {
    return rpcServer_.start();
}

void GatewayPushServer::stop() {
    rpcServer_.stop();
}

bool GatewayPushServer::isRunning() const noexcept {
    return rpcServer_.isRunning();
}

uint16_t GatewayPushServer::boundPort() const noexcept {
    return rpcServer_.boundPort();
}

const std::string& GatewayPushServer::activeCertPath() const noexcept {
    return rpcServer_.activeCertPath();
}

void GatewayPushServer::setServing(bool serving) {
    rpcServer_.setServing(serving);
}

uint64_t GatewayPushServer::requestCount() const noexcept {
    return rpcServer_.requestCount();
}

uint64_t GatewayPushServer::tracedRequestCount() const noexcept {
    return rpcServer_.tracedRequestCount();
}

GatewayPushClient::GatewayPushClient(ServiceRpcClientConfig rpcConfig)
    : rpcClient_(std::move(rpcConfig)) {}

GatewayPushClient::~GatewayPushClient() {
    disconnect();
}

GameResult<void> GatewayPushClient::connect() {
    return rpcClient_.connect();
}

void GatewayPushClient::disconnect() {
    rpcClient_.disconnect();
}

bool GatewayPushClient::isConnected() const noexcept {
    return rpcClient_.isConnected();
}

GameResult<bool> GatewayPushClient::checkHealth() const {
    return rpcClient_.checkHealth(GatewayPushServer::kServiceName);
}

GameResult<uint64_t> GatewayPushClient::pushFrames(const ServerPushBatch& batch) {
    kcenon::container::value_container req;
    rpc_codec::encodePushBatch(req, batch);
    auto res = rpcClient_.callUnary(kMethodGatewayPushFrames, req);
    if (res.is_err()) {
        return GameResult<uint64_t>::err(res.error());
    }
    return GameResult<uint64_t>::ok(rpc_codec::getU64(res.value(), "delivered_count"));
}

std::size_t GatewayPushClient::refreshEndpointHealth(std::string_view serviceName) {
    return rpcClient_.refreshEndpointHealth(serviceName.empty() ? GatewayPushServer::kServiceName
                                                                : serviceName);
}

RpcCircuitState GatewayPushClient::circuitState() const noexcept {
    return rpcClient_.circuitState();
}

void GatewayPushClient::resetCircuitBreaker() {
    rpcClient_.resetCircuitBreaker();
}

}  // namespace cgs::service
