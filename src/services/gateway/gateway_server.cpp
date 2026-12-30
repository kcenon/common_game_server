/// @file gateway_server.cpp
/// @brief GatewayServer implementation orchestrating session management,
///        authentication delegation, message routing, and rate limiting.

#include "cgs/service/gateway_server.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_result.hpp"
#include "cgs/service/auth_grpc.hpp"
#include "cgs/service/auth_server.hpp"
#include "cgs/service/gateway_session_manager.hpp"
#include "cgs/service/json_util.hpp"
#include "cgs/service/route_table.hpp"
#include "cgs/service/token_bucket.hpp"

#include <atomic>
#include <functional>
#include <sstream>
#include <string>

namespace cgs::service {

using cgs::foundation::ErrorCode;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;
using cgs::foundation::SessionId;

// -- Helpers ------------------------------------------------------------------

namespace {

GatewayAction makeReply(uint16_t opcode, std::vector<uint8_t> payload = {}) {
    GatewayAction action;
    action.type = GatewayActionType::Reply;
    action.replyOpcode = opcode;
    action.replyPayload = std::move(payload);
    return action;
}

GatewayAction makeForward(std::string service) {
    GatewayAction action;
    action.type = GatewayActionType::Forward;
    action.targetService = std::move(service);
    return action;
}

GatewayAction makeDrop(std::string reason) {
    GatewayAction action;
    action.type = GatewayActionType::Drop;
    action.reason = std::move(reason);
    return action;
}

std::vector<uint8_t> statusPayload(bool success) {
    return {success ? static_cast<uint8_t>(0x00) : static_cast<uint8_t>(0x01)};
}

std::vector<uint8_t> toBytes(std::string_view s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

std::vector<uint8_t> authErrorJson(std::string_view action, const kcenon::common::error_info& err) {
    std::ostringstream oss;
    oss << R"({"ok":false,"action":")" << json::escape(action) << R"(","code":)" << err.code
        << R"(,"error":")" << json::escape(err.message) << R"("})";
    return toBytes(oss.str());
}

std::vector<uint8_t> tokenPairReplyJson(std::string_view action, const TokenPair& tp) {
    std::ostringstream oss;
    oss << R"({"ok":true,"action":")" << json::escape(action) << R"(","access_token":")"
        << json::escape(tp.accessToken) << R"(","refresh_token":")" << json::escape(tp.refreshToken)
        << R"(","access_expires_in":)" << tp.accessExpiresIn.count() << R"(,"refresh_expires_in":)"
        << tp.refreshExpiresIn.count() << '}';
    return toBytes(oss.str());
}

std::vector<uint8_t> registerReplyJson(const UserRecord& user) {
    std::ostringstream oss;
    oss << R"({"ok":true,"action":"register","user_id":)" << user.id << R"(,"username":")"
        << json::escape(user.username) << R"("})";
    return toBytes(oss.str());
}

}  // anonymous namespace

// -- Impl ---------------------------------------------------------------------

struct GatewayServer::Impl {
    using TokenValidatorFn = std::function<GameResult<TokenClaims>(std::string_view)>;
    using RegisterUserFn = std::function<GameResult<UserRecord>(const UserCredentials&)>;
    using LoginUserFn = std::function<GameResult<TokenPair>(
        std::string_view, std::string_view, const std::string&)>;
    using RefreshTokenFn = std::function<GameResult<TokenPair>(std::string_view)>;

    GatewayConfig config;
    TokenValidatorFn validateTokenFn;
    RegisterUserFn registerUserFn;
    LoginUserFn loginFn;
    RefreshTokenFn refreshTokenFn;

    GatewaySessionManager sessions;
    RouteTable routes;
    TokenBucket rateLimiter;

    std::atomic<bool> running{false};
    std::atomic<uint64_t> messagesRouted{0};
    std::atomic<uint64_t> messagesDropped{0};
    std::atomic<uint64_t> authSuccessCount{0};
    std::atomic<uint64_t> authFailureCount{0};
    std::atomic<uint64_t> rateLimitHits{0};

    explicit Impl(GatewayConfig cfg,
                  TokenValidatorFn validator,
                  RegisterUserFn regFn = {},
                  LoginUserFn loginFnArg = {},
                  RefreshTokenFn refreshFn = {})
        : config(std::move(cfg)),
          validateTokenFn(std::move(validator)),
          registerUserFn(std::move(regFn)),
          loginFn(std::move(loginFnArg)),
          refreshTokenFn(std::move(refreshFn)),
          sessions(config.maxConnections),
          rateLimiter(config.rateLimitCapacity, config.rateLimitRefillRate) {}

    /// Handle gateway-level opcodes (0x0000-0x00FF) internally.
    GameResult<GatewayAction> handleGatewayOpcode(SessionId sessionId,
                                                  uint16_t opcode,
                                                  std::vector<uint8_t> payload,
                                                  const ClientSession& session) {
        switch (opcode) {
            case GatewayOpcode::Authenticate: {
                if (session.state != ClientState::Unauthenticated) {
                    messagesDropped.fetch_add(1, std::memory_order_relaxed);
                    return GameResult<GatewayAction>::ok(makeDrop("already authenticated"));
                }

                std::string token(payload.begin(), payload.end());
                auto validationResult =
                    validateTokenFn ? validateTokenFn(token)
                                    : GameResult<TokenClaims>::err(makeError(
                                          ErrorCode::RpcUnavailable, "auth validator unavailable"));

                if (validationResult.is_err()) {
                    authFailureCount.fetch_add(1, std::memory_order_relaxed);
                    return GameResult<GatewayAction>::ok(
                        makeReply(GatewayOpcode::AuthResult, statusPayload(false)));
                }

                auto& claims = validationResult.value();
                uint64_t userId = 0;
                try {
                    userId = std::stoull(claims.subject);
                } catch (...) {
                    // Subject might not be numeric; use 0.
                }

                if (!sessions.authenticateSession(sessionId, claims, userId)) {
                    authFailureCount.fetch_add(1, std::memory_order_relaxed);
                    return GameResult<GatewayAction>::ok(
                        makeReply(GatewayOpcode::AuthResult, statusPayload(false)));
                }
                authSuccessCount.fetch_add(1, std::memory_order_relaxed);
                return GameResult<GatewayAction>::ok(
                    makeReply(GatewayOpcode::AuthResult, statusPayload(true)));
            }

            case GatewayOpcode::Register: {
                if (!registerUserFn) {
                    return GameResult<GatewayAction>::ok(makeReply(
                        GatewayOpcode::AuthTokensReply,
                        authErrorJson(
                            "register",
                            makeError(ErrorCode::RpcUnavailable, "auth service unavailable"))));
                }
                std::string body(payload.begin(), payload.end());
                auto fields = json::parseFlatObject(body);
                if (!fields.has_value()) {
                    return GameResult<GatewayAction>::ok(
                        makeReply(GatewayOpcode::AuthTokensReply,
                                  authErrorJson("register",
                                                makeError(ErrorCode::InvalidJsonData,
                                                          "expected JSON credentials payload"))));
                }
                UserCredentials creds;
                if (auto it = fields->find("username"); it != fields->end()) {
                    creds.username = it->second;
                }
                if (auto it = fields->find("email"); it != fields->end()) {
                    creds.email = it->second;
                }
                if (auto it = fields->find("password"); it != fields->end()) {
                    creds.password = it->second;
                }
                auto regRes = registerUserFn(creds);
                if (regRes.is_err()) {
                    return GameResult<GatewayAction>::ok(makeReply(
                        GatewayOpcode::AuthTokensReply, authErrorJson("register", regRes.error())));
                }
                return GameResult<GatewayAction>::ok(
                    makeReply(GatewayOpcode::AuthTokensReply, registerReplyJson(regRes.value())));
            }

            case GatewayOpcode::Login: {
                if (!loginFn) {
                    return GameResult<GatewayAction>::ok(makeReply(
                        GatewayOpcode::AuthTokensReply,
                        authErrorJson(
                            "login",
                            makeError(ErrorCode::RpcUnavailable, "auth service unavailable"))));
                }
                std::string body(payload.begin(), payload.end());
                auto fields = json::parseFlatObject(body);
                if (!fields.has_value()) {
                    return GameResult<GatewayAction>::ok(
                        makeReply(GatewayOpcode::AuthTokensReply,
                                  authErrorJson("login",
                                                makeError(ErrorCode::InvalidJsonData,
                                                          "expected JSON credentials payload"))));
                }
                std::string username;
                std::string password;
                if (auto it = fields->find("username"); it != fields->end()) {
                    username = it->second;
                }
                if (auto it = fields->find("password"); it != fields->end()) {
                    password = it->second;
                }
                auto loginRes = loginFn(username, password, session.remoteAddress);
                if (loginRes.is_err()) {
                    return GameResult<GatewayAction>::ok(makeReply(
                        GatewayOpcode::AuthTokensReply, authErrorJson("login", loginRes.error())));
                }
                return GameResult<GatewayAction>::ok(makeReply(
                    GatewayOpcode::AuthTokensReply, tokenPairReplyJson("login", loginRes.value())));
            }

            case GatewayOpcode::RefreshToken: {
                if (!refreshTokenFn) {
                    return GameResult<GatewayAction>::ok(makeReply(
                        GatewayOpcode::AuthTokensReply,
                        authErrorJson(
                            "refresh",
                            makeError(ErrorCode::RpcUnavailable, "auth service unavailable"))));
                }
                std::string body(payload.begin(), payload.end());
                std::string refreshTok = body;
                if (auto fields = json::parseFlatObject(body); fields.has_value()) {
                    if (auto it = fields->find("refresh_token"); it != fields->end()) {
                        refreshTok = it->second;
                    }
                }
                auto refreshRes = refreshTokenFn(refreshTok);
                if (refreshRes.is_err()) {
                    return GameResult<GatewayAction>::ok(
                        makeReply(GatewayOpcode::AuthTokensReply,
                                  authErrorJson("refresh", refreshRes.error())));
                }
                return GameResult<GatewayAction>::ok(
                    makeReply(GatewayOpcode::AuthTokensReply,
                              tokenPairReplyJson("refresh", refreshRes.value())));
            }

            case GatewayOpcode::MigrationAck: {
                if (session.state != ClientState::Migrating) {
                    messagesDropped.fetch_add(1, std::memory_order_relaxed);
                    return GameResult<GatewayAction>::ok(makeDrop("not in migration state"));
                }

                (void)sessions.completeMigration(sessionId);
                return GameResult<GatewayAction>::ok(makeDrop("migration ack processed"));
            }

            case GatewayOpcode::Pong: {
                // Pong is a heartbeat response; activity already touched.
                return GameResult<GatewayAction>::ok(makeDrop("pong received"));
            }

            default: {
                messagesDropped.fetch_add(1, std::memory_order_relaxed);
                return GameResult<GatewayAction>::ok(makeDrop("unknown gateway opcode"));
            }
        }
    }
};

// -- Construction / destruction / move ----------------------------------------

GatewayServer::GatewayServer(GatewayConfig config, std::shared_ptr<AuthServer> authServer)
    : impl_(std::make_unique<Impl>(
          std::move(config),
          [auth = authServer](std::string_view token) -> GameResult<TokenClaims> {
              if (!auth) {
                  return GameResult<TokenClaims>::err(
                      makeError(ErrorCode::RpcUnavailable, "auth server unavailable"));
              }
              return auth->validateToken(token);
          },
          [auth = authServer](const UserCredentials& creds) -> GameResult<UserRecord> {
              if (!auth) {
                  return GameResult<UserRecord>::err(
                      makeError(ErrorCode::RpcUnavailable, "auth server unavailable"));
              }
              return auth->registerUser(creds);
          },
          [auth = authServer](std::string_view username,
                              std::string_view password,
                              const std::string& clientIp) -> GameResult<TokenPair> {
              if (!auth) {
                  return GameResult<TokenPair>::err(
                      makeError(ErrorCode::RpcUnavailable, "auth server unavailable"));
              }
              return auth->login(username, password, clientIp);
          },
          [auth = authServer](std::string_view refreshToken) -> GameResult<TokenPair> {
              if (!auth) {
                  return GameResult<TokenPair>::err(
                      makeError(ErrorCode::RpcUnavailable, "auth server unavailable"));
              }
              return auth->refreshToken(refreshToken);
          })) {}

GatewayServer::GatewayServer(GatewayConfig config, std::shared_ptr<AuthGrpcClient> authClient)
    : impl_(std::make_unique<Impl>(
          std::move(config),
          [client = authClient](std::string_view token) -> GameResult<TokenClaims> {
              if (!client) {
                  return GameResult<TokenClaims>::err(
                      makeError(ErrorCode::RpcUnavailable, "auth gRPC client unavailable"));
              }
              return client->validateToken(token);
          },
          [client = authClient](const UserCredentials& creds) -> GameResult<UserRecord> {
              if (!client) {
                  return GameResult<UserRecord>::err(
                      makeError(ErrorCode::RpcUnavailable, "auth gRPC client unavailable"));
              }
              return client->registerUser(creds);
          },
          [client = authClient](std::string_view username,
                                std::string_view password,
                                const std::string& clientIp) -> GameResult<TokenPair> {
              if (!client) {
                  return GameResult<TokenPair>::err(
                      makeError(ErrorCode::RpcUnavailable, "auth gRPC client unavailable"));
              }
              return client->login(username, password, clientIp);
          },
          [client = authClient](std::string_view refreshToken) -> GameResult<TokenPair> {
              if (!client) {
                  return GameResult<TokenPair>::err(
                      makeError(ErrorCode::RpcUnavailable, "auth gRPC client unavailable"));
              }
              return client->refreshToken(refreshToken);
          })) {}

GatewayServer::~GatewayServer() {
    if (impl_ && impl_->running.load()) {
        stop();
    }
}

GatewayServer::GatewayServer(GatewayServer&&) noexcept = default;
GatewayServer& GatewayServer::operator=(GatewayServer&&) noexcept = default;

// -- Lifecycle ----------------------------------------------------------------

GameResult<void> GatewayServer::start() {
    if (impl_->running.load()) {
        return GameResult<void>::err(
            makeError(ErrorCode::GatewayAlreadyStarted, "gateway server is already running"));
    }

    impl_->running.store(true);
    return GameResult<void>::ok(std::monostate{});
}

void GatewayServer::stop() {
    impl_->running.store(false);
}

bool GatewayServer::isRunning() const noexcept {
    return impl_->running.load();
}

// -- Route configuration ------------------------------------------------------

void GatewayServer::addRoute(uint16_t opcodeMin,
                             uint16_t opcodeMax,
                             std::string service,
                             bool requiresAuth) {
    impl_->routes.addRoute(opcodeMin, opcodeMax, std::move(service), requiresAuth);
}

// -- Connection handling ------------------------------------------------------

GameResult<void> GatewayServer::handleConnect(SessionId sessionId, std::string remoteAddress) {
    if (!impl_->running.load()) {
        return GameResult<void>::err(
            makeError(ErrorCode::GatewayNotStarted, "gateway server is not running"));
    }

    if (!impl_->sessions.createSession(sessionId, std::move(remoteAddress))) {
        return GameResult<void>::err(makeError(ErrorCode::ConnectionLimitReached,
                                               "connection limit reached or duplicate session"));
    }

    return GameResult<void>::ok(std::monostate{});
}

void GatewayServer::handleDisconnect(SessionId sessionId) {
    auto session = impl_->sessions.getSession(sessionId);
    impl_->sessions.removeSession(sessionId);
    if (session.has_value() && !impl_->sessions.hasSessionsFromAddress(session->remoteAddress)) {
        impl_->rateLimiter.remove(session->remoteAddress);
    }
}

GameResult<GatewayAction> GatewayServer::handleMessage(SessionId sessionId,
                                                       uint16_t opcode,
                                                       std::vector<uint8_t> payload) {
    if (!impl_->running.load()) {
        return GameResult<GatewayAction>::err(
            makeError(ErrorCode::GatewayNotStarted, "gateway server is not running"));
    }

    auto session = impl_->sessions.getSession(sessionId);
    if (!session.has_value()) {
        return GameResult<GatewayAction>::err(
            makeError(ErrorCode::SessionNotFound, "session not found"));
    }

    // Rate limit check using the client's IP address.
    if (!impl_->rateLimiter.consume(session->remoteAddress)) {
        impl_->rateLimitHits.fetch_add(1, std::memory_order_relaxed);
        impl_->messagesDropped.fetch_add(1, std::memory_order_relaxed);
        return GameResult<GatewayAction>::err(
            makeError(ErrorCode::GatewayRateLimited, "rate limit exceeded"));
    }

    // Update activity timestamp.
    impl_->sessions.touchSession(sessionId);

    // Handle gateway-level opcodes (0x0000-0x00FF).
    if (RouteTable::isGatewayOpcode(opcode)) {
        return impl_->handleGatewayOpcode(sessionId, opcode, std::move(payload), *session);
    }

    // Resolve the route for non-gateway opcodes.
    auto match = impl_->routes.resolve(opcode);
    if (!match.has_value()) {
        impl_->messagesDropped.fetch_add(1, std::memory_order_relaxed);
        return GameResult<GatewayAction>::ok(makeDrop("no route for opcode"));
    }

    // Check authentication requirement.
    if (match->requiresAuth && session->state != ClientState::Authenticated) {
        impl_->messagesDropped.fetch_add(1, std::memory_order_relaxed);
        return GameResult<GatewayAction>::err(
            makeError(ErrorCode::ClientNotAuthenticated, "authentication required for this route"));
    }

    impl_->messagesRouted.fetch_add(1, std::memory_order_relaxed);
    return GameResult<GatewayAction>::ok(makeForward(match->service));
}

// -- Migration ----------------------------------------------------------------

GameResult<void> GatewayServer::initiateServerTransfer(SessionId sessionId,
                                                       std::string targetService) {
    if (!impl_->running.load()) {
        return GameResult<void>::err(
            makeError(ErrorCode::GatewayNotStarted, "gateway server is not running"));
    }

    if (!impl_->sessions.beginMigration(sessionId, std::move(targetService))) {
        return GameResult<void>::err(makeError(ErrorCode::MigrationFailed,
                                               "cannot begin migration (session not authenticated "
                                               "or not found)"));
    }

    return GameResult<void>::ok(std::monostate{});
}

GameResult<void> GatewayServer::initiateGameNodeTransfer(SessionId sessionId,
                                                         std::string targetGameNode,
                                                         uint32_t targetInstanceId) {
    if (!impl_->running.load()) {
        return GameResult<void>::err(
            makeError(ErrorCode::GatewayNotStarted, "gateway server is not running"));
    }

    if (targetGameNode.empty()) {
        return GameResult<void>::err(
            makeError(ErrorCode::InvalidArgument, "target game node cannot be empty"));
    }

    if (!impl_->sessions.beginMigration(
            sessionId, "game", std::move(targetGameNode), targetInstanceId)) {
        return GameResult<void>::err(makeError(ErrorCode::MigrationFailed,
                                               "cannot begin migration (session not authenticated "
                                               "or not found)"));
    }

    return GameResult<void>::ok(std::monostate{});
}

bool GatewayServer::assignGameNode(SessionId sessionId, std::string nodeId, uint32_t instanceId) {
    return impl_->sessions.assignGameNode(sessionId, std::move(nodeId), instanceId);
}

std::optional<ClientSession> GatewayServer::findSessionByUserId(uint64_t userId) const {
    return impl_->sessions.findSessionByUserId(userId);
}

// -- Maintenance --------------------------------------------------------------

std::vector<SessionId> GatewayServer::cleanupIdleSessions() {
    auto idle = impl_->sessions.findIdleSessions(impl_->config.idleTimeout);
    for (auto sid : idle) {
        handleDisconnect(sid);
    }
    return idle;
}

std::vector<SessionId> GatewayServer::cleanupExpiredAuth() {
    auto expired = impl_->sessions.findExpiredAuthSessions(impl_->config.authTimeout);
    for (auto sid : expired) {
        handleDisconnect(sid);
    }
    return expired;
}

std::vector<SessionId> GatewayServer::authenticatedSessionIds() const {
    std::vector<SessionId> out;
    for (const auto& s : impl_->sessions.getSessionsByState(ClientState::Authenticated)) {
        out.push_back(s.sessionId);
    }
    for (const auto& s : impl_->sessions.getSessionsByState(ClientState::Migrating)) {
        out.push_back(s.sessionId);
    }
    return out;
}

std::optional<ClientSession> GatewayServer::getSession(SessionId sessionId) const {
    return impl_->sessions.getSession(sessionId);
}

// -- Statistics ---------------------------------------------------------------

GatewayStats GatewayServer::stats() const {
    GatewayStats s;
    s.totalConnections = impl_->sessions.sessionCount();
    s.authenticatedConnections = impl_->sessions.sessionCount(ClientState::Authenticated);
    s.unauthenticatedConnections = impl_->sessions.sessionCount(ClientState::Unauthenticated);
    s.migratingConnections = impl_->sessions.sessionCount(ClientState::Migrating);
    s.messagesRouted = impl_->messagesRouted.load(std::memory_order_relaxed);
    s.messagesDropped = impl_->messagesDropped.load(std::memory_order_relaxed);
    s.authSuccessCount = impl_->authSuccessCount.load(std::memory_order_relaxed);
    s.authFailureCount = impl_->authFailureCount.load(std::memory_order_relaxed);
    s.rateLimitHits = impl_->rateLimitHits.load(std::memory_order_relaxed);
    return s;
}

const GatewayConfig& GatewayServer::config() const noexcept {
    return impl_->config;
}

}  // namespace cgs::service
