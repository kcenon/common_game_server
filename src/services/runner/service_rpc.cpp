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
#include <cstdio>
#include <filesystem>
#include <kcenon/network/facade/grpc_facade.h>
#include <kcenon/network/grpc/grpc_types.h>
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
    std::unique_ptr<kcenon::network::core::grpc_server> server;

    std::atomic<uint64_t> requestCount{0};
    std::atomic<uint64_t> tracedRequestCount{0};

    kcenon::network::grpc::unary_handler_t wrapHandler(std::string method,
                                                       RpcUnaryHandler handler) {
        return [this, method = std::move(method), fn = std::move(handler)](
                   const kcenon::network::grpc::grpc_request& req)
                   -> kcenon::network::grpc::grpc_response {
            using kcenon::network::grpc::grpc_response;
            using kcenon::network::grpc::grpc_status;
            using kcenon::network::grpc::grpc_status_code;

            requestCount.fetch_add(1, std::memory_order_relaxed);
            GameMetrics::instance().incrementCounter("cgs_rpc_server_requests_total");

            const std::string incomingTp =
                findHeaderCaseInsensitive(req.metadata, kTraceparentHeader);
            cgs::foundation::TraceSpan span;
            if (looksLikeW3cTraceparent(incomingTp)) {
                tracedRequestCount.fetch_add(1, std::memory_order_relaxed);
                GameMetrics::instance().incrementCounter("cgs_rpc_traced_requests_total");
                span = GameMetrics::instance().startSpanFromTraceparent(incomingTp,
                                                                        "rpc.server:" + method);
            } else {
                span = GameMetrics::instance().startSpan("rpc.server:" + method);
            }

            CorrelationScope corrScope(span.traceId, span.spanId);

            struct SpanFinisher {
                cgs::foundation::TraceSpan& ref;
                ~SpanFinisher() { GameMetrics::instance().endSpan(ref); }
            } spanGuard{span};

            kcenon::container::value_container reqVc;
            if (!req.payload.empty()) {
                auto dec = reqVc.deserialize(
                    std::span<const uint8_t>(req.payload.data(), req.payload.size()),
                    kcenon::container::value_container::serialization_format::msgpack);
                if (dec.is_err()) {
                    grpc_response resp{};
                    resp.status = grpc_status{grpc_status_code::invalid_argument,
                                              "failed to decode MessagePack RPC payload"};
                    resp.trailers.emplace_back(
                        std::string(kErrorCodeTrailer),
                        std::to_string(static_cast<int>(ErrorCode::InvalidBinaryData)));
                    return resp;
                }
            }

            RpcCallContext ctx;
            ctx.fullMethod = method;
            ctx.traceparent = span.traceparent();
            ctx.traceId = span.traceId;
            ctx.spanId = span.spanId;

            auto result = fn(ctx, reqVc);

            grpc_response resp{};
            if (!ctx.traceparent.empty()) {
                resp.metadata.emplace_back(std::string(kTraceparentHeader), ctx.traceparent);
            }

            if (result.is_err()) {
                const auto ec = cgs::foundation::errorCode(result.error());
                resp.status = grpc_status{mapErrorCodeToGrpcStatus(ec), result.error().message};
                resp.trailers.emplace_back(std::string(kErrorCodeTrailer),
                                           std::to_string(static_cast<int>(ec)));
                return resp;
            }

            auto enc = result.value().serialize(
                kcenon::container::value_container::serialization_format::msgpack);
            if (enc.is_err()) {
                resp.status = grpc_status{grpc_status_code::internal,
                                          "failed to serialize MessagePack RPC response"};
                resp.trailers.emplace_back(
                    std::string(kErrorCodeTrailer),
                    std::to_string(static_cast<int>(ErrorCode::SerializationError)));
                return resp;
            }

            resp.status = grpc_status{grpc_status_code::ok, ""};
            resp.payload = std::move(enc).value();
            return resp;
        };
    }
};

ServiceRpcServer::ServiceRpcServer(ServiceRpcServerConfig config)
    : impl_(std::make_unique<Impl>()) {
    impl_->config = std::move(config);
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

    kcenon::network::tls_policy_config pol{};
    pol.cert_chain_path = impl_->activeCertPath;
    pol.private_key_path = impl_->activeKeyPath;
    // Only set ca_bundle_path on servers when mTLS is explicitly enabled.
    if (impl_->config.tls.verifyPeer && !impl_->config.tls.caPath.empty()) {
        pol.ca_bundle_path = impl_->config.tls.caPath;
    }
    cfg.security = kcenon::network::transport_security::tls_strict(pol);

    auto server = std::make_unique<kcenon::network::core::grpc_server>(std::move(cfg));
    for (const auto& [method, handler] : impl_->handlers) {
        server->register_unary(method, impl_->wrapHandler(method, handler));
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

// ── ServiceRpcClient ────────────────────────────────────────────────────────

struct ServiceRpcClient::Impl {
    ServiceRpcClientConfig config;
    mutable std::mutex connectMu;
    std::unique_ptr<kcenon::network::core::grpc_client> client;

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

        kcenon::network::tls_policy_config pol{};
        pol.server_name = config.tls.serverName.empty() ? "localhost" : config.tls.serverName;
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

        client = std::make_unique<kcenon::network::core::grpc_client>(std::move(cfg));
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
};

ServiceRpcClient::ServiceRpcClient(ServiceRpcClientConfig config)
    : impl_(std::make_unique<Impl>()) {
    impl_->config = std::move(config);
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

GameResult<kcenon::container::value_container> ServiceRpcClient::callUnary(
    const std::string& fullMethod, const kcenon::container::value_container& request) {
    kcenon::network::core::grpc_client* rawClient = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->connectMu);
        if (!impl_->client || !impl_->client->is_connected()) {
            if (!impl_->config.autoReconnect) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "gRPC client is not connected"));
            }
            auto connRes = impl_->connectLocked();
            if (connRes.is_err()) {
                return GameResult<kcenon::container::value_container>::err(connRes.error());
            }
        }
        rawClient = impl_->client.get();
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
    auto rpcRes = rawClient->call_unary(fullMethod, encoded.value(), metadata);
    if (rpcRes.is_err()) {
        return GameResult<kcenon::container::value_container>::err(
            makeError(mapNetworkTransportError(rpcRes.error().code),
                      fullMethod + ": " + rpcRes.error().message));
    }

    const auto& resp = rpcRes.value();
    if (!resp.status.ok()) {
        const auto exactCode = parseErrorCodeTrailer(resp.trailers, resp.metadata);
        const ErrorCode ec = exactCode.value_or(mapGrpcStatusToErrorCode(resp.status.code));
        return GameResult<kcenon::container::value_container>::err(makeError(
            ec, resp.status.message.empty() ? fullMethod + " failed" : resp.status.message));
    }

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

}  // namespace cgs::service
