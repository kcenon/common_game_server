/// @file auth_grpc.cpp
/// @brief gRPC server and client implementation for cgs.auth.v1.AuthService.

#include "cgs/service/auth_grpc.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/service/auth_server.hpp"

#include <chrono>

namespace cgs::service {

namespace {

using cgs::foundation::ErrorCode;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;

constexpr const char* kMethodRegisterUser = "/cgs.auth.v1.AuthService/RegisterUser";
constexpr const char* kMethodLogin = "/cgs.auth.v1.AuthService/Login";
constexpr const char* kMethodValidateToken = "/cgs.auth.v1.AuthService/ValidateToken";
constexpr const char* kMethodRefreshToken = "/cgs.auth.v1.AuthService/RefreshToken";
constexpr const char* kMethodLogout = "/cgs.auth.v1.AuthService/Logout";

int64_t toUnixSeconds(std::chrono::system_clock::time_point tp) noexcept {
    return std::chrono::duration_cast<std::chrono::seconds>(tp.time_since_epoch()).count();
}

std::chrono::system_clock::time_point fromUnixSeconds(int64_t sec) noexcept {
    return std::chrono::system_clock::time_point(std::chrono::seconds(sec));
}

kcenon::container::value_container encodeTokenPair(const TokenPair& tp) {
    kcenon::container::value_container vc;
    rpc_codec::setString(vc, "access_token", tp.accessToken);
    rpc_codec::setString(vc, "refresh_token", tp.refreshToken);
    rpc_codec::setI64(vc, "access_expires_in", tp.accessExpiresIn.count());
    rpc_codec::setI64(vc, "refresh_expires_in", tp.refreshExpiresIn.count());
    return vc;
}

TokenPair decodeTokenPair(const kcenon::container::value_container& vc) {
    TokenPair tp;
    tp.accessToken = rpc_codec::getString(vc, "access_token");
    tp.refreshToken = rpc_codec::getString(vc, "refresh_token");
    tp.accessExpiresIn = std::chrono::seconds(rpc_codec::getI64(vc, "access_expires_in"));
    tp.refreshExpiresIn = std::chrono::seconds(rpc_codec::getI64(vc, "refresh_expires_in"));
    return tp;
}

}  // namespace

// ── AuthGrpcServer ──────────────────────────────────────────────────────────

AuthGrpcServer::AuthGrpcServer(std::shared_ptr<AuthServer> authServer,
                               ServiceRpcServerConfig rpcConfig)
    : authServer_(std::move(authServer)), rpcServer_([&] {
          if (rpcConfig.serviceName.empty() || rpcConfig.serviceName == "cgs.service") {
              rpcConfig.serviceName = std::string(kServiceName);
          }
          return std::move(rpcConfig);
      }()) {
    rpcServer_.registerUnary(
        kMethodRegisterUser,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!authServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "auth server unavailable"));
            }
            UserCredentials creds;
            creds.username = rpc_codec::getString(req, "username");
            creds.email = rpc_codec::getString(req, "email");
            creds.password = rpc_codec::getString(req, "password");

            auto res = authServer_->registerUser(creds);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }

            const auto& u = res.value();
            kcenon::container::value_container resp;
            rpc_codec::setU64(resp, "id", u.id);
            rpc_codec::setString(resp, "username", u.username);
            rpc_codec::setString(resp, "email", u.email);
            rpc_codec::setU32(resp, "status", static_cast<uint32_t>(u.status));
            rpc_codec::setStringList(resp, "roles", u.roles);
            rpc_codec::setI64(resp, "created_at_s", toUnixSeconds(u.createdAt));
            rpc_codec::setI64(resp, "updated_at_s", toUnixSeconds(u.updatedAt));
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    rpcServer_.registerUnary(
        kMethodLogin,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!authServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "auth server unavailable"));
            }
            const auto username = rpc_codec::getString(req, "username");
            const auto password = rpc_codec::getString(req, "password");
            const auto clientIp = rpc_codec::getString(req, "client_ip");

            auto res = authServer_->login(username, password, clientIp);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            return GameResult<kcenon::container::value_container>::ok(encodeTokenPair(res.value()));
        });

    rpcServer_.registerUnary(
        kMethodValidateToken,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!authServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "auth server unavailable"));
            }
            const auto accessToken = rpc_codec::getString(req, "access_token");
            auto res = authServer_->validateToken(accessToken);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }

            const auto& claims = res.value();
            kcenon::container::value_container resp;
            rpc_codec::setString(resp, "subject", claims.subject);
            rpc_codec::setString(resp, "username", claims.username);
            rpc_codec::setString(resp, "jti", claims.jti);
            rpc_codec::setStringList(resp, "roles", claims.roles);
            rpc_codec::setI64(resp, "issued_at_s", toUnixSeconds(claims.issuedAt));
            rpc_codec::setI64(resp, "expires_at_s", toUnixSeconds(claims.expiresAt));
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    rpcServer_.registerUnary(
        kMethodRefreshToken,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!authServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "auth server unavailable"));
            }
            const auto refreshToken = rpc_codec::getString(req, "refresh_token");
            auto res = authServer_->refreshToken(refreshToken);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            return GameResult<kcenon::container::value_container>::ok(encodeTokenPair(res.value()));
        });

    rpcServer_.registerUnary(
        kMethodLogout,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!authServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "auth server unavailable"));
            }
            const auto refreshToken = rpc_codec::getString(req, "refresh_token");
            auto res = authServer_->logout(refreshToken);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            return GameResult<kcenon::container::value_container>::ok(
                kcenon::container::value_container{});
        });
}

AuthGrpcServer::~AuthGrpcServer() {
    stop();
}

GameResult<void> AuthGrpcServer::start() {
    return rpcServer_.start();
}

void AuthGrpcServer::stop() {
    rpcServer_.stop();
}

bool AuthGrpcServer::isRunning() const noexcept {
    return rpcServer_.isRunning();
}

uint16_t AuthGrpcServer::boundPort() const noexcept {
    return rpcServer_.boundPort();
}

const std::string& AuthGrpcServer::activeCertPath() const noexcept {
    return rpcServer_.activeCertPath();
}

void AuthGrpcServer::setServing(bool serving) {
    rpcServer_.setServing(serving);
}

uint64_t AuthGrpcServer::requestCount() const noexcept {
    return rpcServer_.requestCount();
}

uint64_t AuthGrpcServer::tracedRequestCount() const noexcept {
    return rpcServer_.tracedRequestCount();
}

// ── AuthGrpcClient ──────────────────────────────────────────────────────────

AuthGrpcClient::AuthGrpcClient(ServiceRpcClientConfig rpcConfig)
    : rpcClient_(std::move(rpcConfig)) {}

AuthGrpcClient::~AuthGrpcClient() {
    disconnect();
}

GameResult<void> AuthGrpcClient::connect() {
    return rpcClient_.connect();
}

void AuthGrpcClient::disconnect() {
    rpcClient_.disconnect();
}

bool AuthGrpcClient::isConnected() const noexcept {
    return rpcClient_.isConnected();
}

GameResult<bool> AuthGrpcClient::checkHealth() const {
    return rpcClient_.checkHealth(AuthGrpcServer::kServiceName);
}

GameResult<UserRecord> AuthGrpcClient::registerUser(const UserCredentials& credentials) {
    kcenon::container::value_container req;
    rpc_codec::setString(req, "username", credentials.username);
    rpc_codec::setString(req, "email", credentials.email);
    rpc_codec::setString(req, "password", credentials.password);

    auto res = rpcClient_.callUnary(kMethodRegisterUser, req);
    if (res.is_err()) {
        return GameResult<UserRecord>::err(res.error());
    }

    const auto& vc = res.value();
    UserRecord u;
    u.id = rpc_codec::getU64(vc, "id");
    u.username = rpc_codec::getString(vc, "username");
    u.email = rpc_codec::getString(vc, "email");
    u.status = static_cast<UserStatus>(rpc_codec::getU32(vc, "status"));
    u.roles = rpc_codec::getStringList(vc, "roles");
    u.createdAt = fromUnixSeconds(rpc_codec::getI64(vc, "created_at_s"));
    u.updatedAt = fromUnixSeconds(rpc_codec::getI64(vc, "updated_at_s"));
    return GameResult<UserRecord>::ok(std::move(u));
}

GameResult<TokenPair> AuthGrpcClient::login(std::string_view username,
                                            std::string_view password,
                                            const std::string& clientIp) {
    kcenon::container::value_container req;
    rpc_codec::setString(req, "username", std::string(username));
    rpc_codec::setString(req, "password", std::string(password));
    rpc_codec::setString(req, "client_ip", clientIp);

    auto res = rpcClient_.callUnary(kMethodLogin, req);
    if (res.is_err()) {
        return GameResult<TokenPair>::err(res.error());
    }
    return GameResult<TokenPair>::ok(decodeTokenPair(res.value()));
}

GameResult<TokenClaims> AuthGrpcClient::validateToken(std::string_view accessToken) {
    kcenon::container::value_container req;
    rpc_codec::setString(req, "access_token", std::string(accessToken));

    auto res = rpcClient_.callUnary(kMethodValidateToken, req);
    if (res.is_err()) {
        return GameResult<TokenClaims>::err(res.error());
    }

    const auto& vc = res.value();
    TokenClaims claims;
    claims.subject = rpc_codec::getString(vc, "subject");
    claims.username = rpc_codec::getString(vc, "username");
    claims.jti = rpc_codec::getString(vc, "jti");
    claims.roles = rpc_codec::getStringList(vc, "roles");
    claims.issuedAt = fromUnixSeconds(rpc_codec::getI64(vc, "issued_at_s"));
    claims.expiresAt = fromUnixSeconds(rpc_codec::getI64(vc, "expires_at_s"));
    return GameResult<TokenClaims>::ok(std::move(claims));
}

GameResult<TokenPair> AuthGrpcClient::refreshToken(std::string_view refreshToken) {
    kcenon::container::value_container req;
    rpc_codec::setString(req, "refresh_token", std::string(refreshToken));

    auto res = rpcClient_.callUnary(kMethodRefreshToken, req);
    if (res.is_err()) {
        return GameResult<TokenPair>::err(res.error());
    }
    return GameResult<TokenPair>::ok(decodeTokenPair(res.value()));
}

GameResult<void> AuthGrpcClient::logout(std::string_view refreshToken) {
    kcenon::container::value_container req;
    rpc_codec::setString(req, "refresh_token", std::string(refreshToken));

    auto res = rpcClient_.callUnary(kMethodLogout, req);
    if (res.is_err()) {
        return GameResult<void>::err(res.error());
    }
    return GameResult<void>::ok(std::monostate{});
}

}  // namespace cgs::service
