/// @file auth_server.cpp
/// @brief AuthServer implementation orchestrating the full auth workflow.
///
/// @see SRS-SVC-001
/// @see SRS-NFR-014

#include "cgs/service/auth_server.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_result.hpp"
#include "cgs/service/input_validator.hpp"
#include "cgs/service/password_hasher.hpp"
#include "cgs/service/rate_limiter.hpp"
#include "cgs/service/token_blacklist.hpp"
#include "cgs/service/token_provider.hpp"
#include "cgs/service/token_store.hpp"
#include "cgs/service/user_repository.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <kcenon/logger/security/audit_logger.h>
#include <mutex>
#include <string>
#include <thread>

namespace cgs::service {

using cgs::foundation::ErrorCode;
using cgs::foundation::makeError;

// -- Construction / destruction -----------------------------------------------

struct AuthServer::CleanupSchedulerState {
    std::mutex mu;
    std::condition_variable cv;
    bool stopRequested = false;
    std::thread worker;

    ~CleanupSchedulerState() { stop(); }

    void stop() {
        {
            std::lock_guard lock(mu);
            stopRequested = true;
        }
        cv.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }
};

AuthServer::AuthServer(AuthConfig config,
                       std::shared_ptr<IUserRepository> userRepo,
                       std::shared_ptr<ITokenStore> tokenStore,
                       std::shared_ptr<ITokenBlacklist> blacklist)
    : config_(std::move(config)),
      userRepo_(std::move(userRepo)),
      tokenStore_(std::move(tokenStore)),
      tokenProvider_(std::make_unique<TokenProvider>(config_)),
      passwordHasher_(std::make_unique<PasswordHasher>()),
      rateLimiter_(
          std::make_unique<RateLimiter>(config_.rateLimitMaxAttempts, config_.rateLimitWindow)),
      blacklist_(blacklist
                     ? std::move(blacklist)
                     : std::make_shared<InMemoryTokenBlacklist>(config_.blacklistCleanupInterval)) {
    // Wire the blacklist into the token provider for validation checks.
    tokenProvider_->setBlacklist(blacklist_.get());
}

AuthServer::~AuthServer() {
    stopCleanupScheduler();
}
AuthServer::AuthServer(AuthServer&&) noexcept = default;
AuthServer& AuthServer::operator=(AuthServer&&) noexcept = default;

// -- Registration (SRS-SVC-001.1) ---------------------------------------------

cgs::foundation::GameResult<UserRecord> AuthServer::registerUser(
    const UserCredentials& credentials) {
    // Validate username format.
    if (!isValidUsername(credentials.username)) {
        auto result = InputValidator::validateUsername(credentials.username);
        return cgs::foundation::GameResult<UserRecord>::err(
            makeError(ErrorCode::InvalidUsername, result.message));
    }

    // Validate email format.
    if (!isValidEmail(credentials.email)) {
        auto result = InputValidator::validateEmail(credentials.email);
        return cgs::foundation::GameResult<UserRecord>::err(
            makeError(ErrorCode::InvalidEmail, result.message));
    }

    // Validate password strength.
    if (!isStrongPassword(credentials.password)) {
        auto result =
            InputValidator::validatePassword(credentials.password, config_.minPasswordLength);
        return cgs::foundation::GameResult<UserRecord>::err(
            makeError(ErrorCode::WeakPassword, result.message));
    }

    // Check for duplicate username.
    if (userRepo_->findByUsername(credentials.username).has_value()) {
        return cgs::foundation::GameResult<UserRecord>::err(
            makeError(ErrorCode::UserAlreadyExists, "username already taken"));
    }

    // Check for duplicate email.
    if (userRepo_->findByEmail(credentials.email).has_value()) {
        return cgs::foundation::GameResult<UserRecord>::err(
            makeError(ErrorCode::UserAlreadyExists, "email already registered"));
    }

    // Hash password.
    auto hashed = passwordHasher_->hash(credentials.password);

    // Build user record.
    UserRecord record;
    record.username = credentials.username;
    record.email = credentials.email;
    record.passwordHash = std::move(hashed.hash);
    record.salt = std::move(hashed.salt);
    record.status = UserStatus::Active;
    record.roles = {"player"};

    // Persist and return.
    auto id = userRepo_->create(std::move(record));
    auto stored = userRepo_->findById(id);
    return cgs::foundation::GameResult<UserRecord>::ok(std::move(*stored));
}

// -- Login (SRS-SVC-001.2, SRS-SVC-001.3) ------------------------------------

cgs::foundation::GameResult<TokenPair> AuthServer::login(std::string_view username,
                                                         std::string_view password,
                                                         const std::string& clientIp) {
    // Rate limit check.
    if (!rateLimiter_->allow(clientIp)) {
        kcenon::logger::security::audit_logger::log_audit_event(
            kcenon::logger::security::audit_logger::audit_event::authentication_failure,
            "rate limit exceeded",
            {{"client_ip", clientIp}});
        return cgs::foundation::GameResult<TokenPair>::err(
            makeError(ErrorCode::RateLimitExceeded, "too many login attempts, try again later"));
    }

    // Find user.
    auto userOpt = userRepo_->findByUsername(username);
    if (!userOpt.has_value()) {
        kcenon::logger::security::audit_logger::log_audit_event(
            kcenon::logger::security::audit_logger::audit_event::authentication_failure,
            "unknown username",
            {{"client_ip", clientIp}});
        return cgs::foundation::GameResult<TokenPair>::err(
            makeError(ErrorCode::InvalidCredentials, "invalid username or password"));
    }

    auto& user = *userOpt;

    // Check account status.
    if (user.status != UserStatus::Active) {
        kcenon::logger::security::audit_logger::log_audit_event(
            kcenon::logger::security::audit_logger::audit_event::authentication_failure,
            "inactive account",
            {{"user_id", std::to_string(user.id)}, {"client_ip", clientIp}});
        return cgs::foundation::GameResult<TokenPair>::err(
            makeError(ErrorCode::AuthenticationFailed, "account is not active"));
    }

    // Verify password.
    if (!passwordHasher_->verify(password, user.passwordHash, user.salt)) {
        kcenon::logger::security::audit_logger::log_audit_event(
            kcenon::logger::security::audit_logger::audit_event::authentication_failure,
            "invalid password",
            {{"user_id", std::to_string(user.id)}, {"client_ip", clientIp}});
        return cgs::foundation::GameResult<TokenPair>::err(
            makeError(ErrorCode::InvalidCredentials, "invalid username or password"));
    }

    // Build claims.
    TokenClaims claims;
    claims.subject = std::to_string(user.id);
    claims.username = user.username;
    claims.roles = user.roles;

    // Generate access token.
    auto accessToken = tokenProvider_->generateAccessToken(claims, config_.accessTokenExpiry);

    // Generate and store refresh token.
    auto refreshTokenStr = TokenProvider::generateRefreshToken();
    RefreshTokenRecord refreshRecord;
    refreshRecord.token = refreshTokenStr;
    refreshRecord.userId = user.id;
    refreshRecord.expiresAt = std::chrono::system_clock::now() + config_.refreshTokenExpiry;
    refreshRecord.revoked = false;
    tokenStore_->store(std::move(refreshRecord));

    // Reset rate limiter on successful login.
    rateLimiter_->reset(clientIp);

    kcenon::logger::security::audit_logger::log_audit_event(
        kcenon::logger::security::audit_logger::audit_event::authentication_success,
        "user authenticated",
        {{"user_id", std::to_string(user.id)}, {"client_ip", clientIp}});

    TokenPair pair;
    pair.accessToken = std::move(accessToken);
    pair.refreshToken = std::move(refreshTokenStr);
    pair.accessExpiresIn = config_.accessTokenExpiry;
    pair.refreshExpiresIn = config_.refreshTokenExpiry;
    return cgs::foundation::GameResult<TokenPair>::ok(std::move(pair));
}

// -- Token refresh (SRS-SVC-001.4) --------------------------------------------

cgs::foundation::GameResult<TokenPair> AuthServer::refreshToken(std::string_view refreshToken) {
    // Look up the refresh token.
    auto recordOpt = tokenStore_->find(refreshToken);
    if (!recordOpt.has_value()) {
        return cgs::foundation::GameResult<TokenPair>::err(
            makeError(ErrorCode::InvalidToken, "refresh token not found"));
    }

    auto& record = *recordOpt;

    // Check revocation.
    if (record.revoked) {
        return cgs::foundation::GameResult<TokenPair>::err(
            makeError(ErrorCode::TokenRevoked, "refresh token has been revoked"));
    }

    // Check expiry.
    if (std::chrono::system_clock::now() > record.expiresAt) {
        return cgs::foundation::GameResult<TokenPair>::err(
            makeError(ErrorCode::RefreshTokenExpired, "refresh token has expired"));
    }

    // Find the user.
    auto userOpt = userRepo_->findById(record.userId);
    if (!userOpt.has_value()) {
        return cgs::foundation::GameResult<TokenPair>::err(
            makeError(ErrorCode::AuthenticationFailed, "user not found for refresh token"));
    }

    auto& user = *userOpt;

    // Revoke the old refresh token (rotation).
    tokenStore_->revoke(refreshToken);

    // Build claims.
    TokenClaims claims;
    claims.subject = std::to_string(user.id);
    claims.username = user.username;
    claims.roles = user.roles;

    // Generate new token pair.
    auto newAccessToken = tokenProvider_->generateAccessToken(claims, config_.accessTokenExpiry);
    auto newRefreshTokenStr = TokenProvider::generateRefreshToken();

    RefreshTokenRecord newRefreshRecord;
    newRefreshRecord.token = newRefreshTokenStr;
    newRefreshRecord.userId = user.id;
    newRefreshRecord.expiresAt = std::chrono::system_clock::now() + config_.refreshTokenExpiry;
    newRefreshRecord.revoked = false;
    tokenStore_->store(std::move(newRefreshRecord));

    TokenPair pair;
    pair.accessToken = std::move(newAccessToken);
    pair.refreshToken = std::move(newRefreshTokenStr);
    pair.accessExpiresIn = config_.accessTokenExpiry;
    pair.refreshExpiresIn = config_.refreshTokenExpiry;
    return cgs::foundation::GameResult<TokenPair>::ok(std::move(pair));
}

// -- Logout (SRS-SVC-001.5) ---------------------------------------------------

cgs::foundation::GameResult<void> AuthServer::logout(std::string_view refreshToken) {
    // Look up the refresh token to identify the user.
    auto recordOpt = tokenStore_->find(refreshToken);
    if (!recordOpt.has_value()) {
        return cgs::foundation::GameResult<void>::err(
            makeError(ErrorCode::InvalidToken, "refresh token not found"));
    }

    // Revoke ALL refresh tokens belonging to this user (all-device logout).
    tokenStore_->revokeAllForUser(recordOpt->userId);
    return cgs::foundation::GameResult<void>::ok(std::monostate{});
}

// -- Token validation ---------------------------------------------------------

cgs::foundation::GameResult<TokenClaims> AuthServer::validateToken(
    std::string_view accessToken) const {
    // TokenProvider::validateAccessToken already checks the blacklist.
    return tokenProvider_->validateAccessToken(accessToken);
}

// -- Access token revocation (SRS-NFR-014) ------------------------------------

cgs::foundation::GameResult<void> AuthServer::revokeAccessToken(std::string_view accessToken) {
    // Decode the token to extract jti and expiry (skip blacklist check
    // during decode since we're about to blacklist it anyway).
    auto parts = std::vector<std::string>{};
    {
        std::size_t start = 0;
        for (int i = 0; i < 2; ++i) {
            auto pos = accessToken.find('.', start);
            if (pos == std::string_view::npos) {
                return cgs::foundation::GameResult<void>::err(
                    makeError(ErrorCode::InvalidToken, "malformed JWT: expected 3 parts"));
            }
            parts.emplace_back(accessToken.substr(start, pos - start));
            start = pos + 1;
        }
        parts.emplace_back(accessToken.substr(start));
    }

    // Validate the token first (this also checks signature and expiry).
    auto result = tokenProvider_->validateAccessToken(accessToken);
    if (result.is_err()) {
        // If the token is already expired, that's fine — no need to blacklist.
        if (cgs::foundation::errorCode(result.error()) == ErrorCode::TokenExpired) {
            return cgs::foundation::GameResult<void>::ok(std::monostate{});
        }
        // If already revoked, also fine.
        if (cgs::foundation::errorCode(result.error()) == ErrorCode::TokenRevoked) {
            return cgs::foundation::GameResult<void>::ok(std::monostate{});
        }
        return cgs::foundation::GameResult<void>::err(result.error());
    }

    auto& claims = result.value();
    if (claims.jti.empty()) {
        return cgs::foundation::GameResult<void>::err(
            makeError(ErrorCode::InvalidToken, "token has no jti claim for revocation"));
    }

    blacklist_->revoke(claims.jti, claims.expiresAt);
    return cgs::foundation::GameResult<void>::ok(std::monostate{});
}

// -- Blacklist maintenance ----------------------------------------------------

std::size_t AuthServer::cleanupBlacklist() {
    return blacklist_->cleanup();
}

void AuthServer::rotateKeys(const AuthConfig& keyConfig) {
    tokenProvider_->updateKeyRing(keyConfig);
}

std::string AuthServer::activeKeyId() const {
    return tokenProvider_->activeKeyId();
}

void AuthServer::startCleanupScheduler(std::chrono::milliseconds interval) {
    stopCleanupScheduler();

    const auto waitInterval = (interval > std::chrono::milliseconds{0})
                                  ? interval
                                  : std::max(std::chrono::milliseconds{1},
                                             std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 config_.blacklistCleanupInterval));

    auto state = std::make_unique<CleanupSchedulerState>();
    auto* rawState = state.get();
    auto blacklist = blacklist_;
    auto tokenStore = tokenStore_;

    state->worker = std::thread([rawState, blacklist, tokenStore, waitInterval]() {
        std::unique_lock lock(rawState->mu);
        while (!rawState->stopRequested) {
            rawState->cv.wait_for(
                lock, waitInterval, [rawState]() { return rawState->stopRequested; });
            if (rawState->stopRequested) {
                break;
            }
            lock.unlock();
            if (blacklist) {
                (void)blacklist->cleanup();
            }
            if (tokenStore) {
                tokenStore->removeExpired();
            }
            lock.lock();
        }
    });

    cleanupState_ = std::move(state);
}

void AuthServer::stopCleanupScheduler() {
    if (cleanupState_) {
        cleanupState_->stop();
        cleanupState_.reset();
    }
}

// -- Validation helpers -------------------------------------------------------

bool AuthServer::isValidEmail(std::string_view email) const {
    return InputValidator::validateEmail(email).valid;
}

bool AuthServer::isValidUsername(std::string_view username) const {
    return InputValidator::validateUsername(username).valid;
}

bool AuthServer::isStrongPassword(std::string_view password) const {
    return InputValidator::validatePassword(password, config_.minPasswordLength).valid;
}

}  // namespace cgs::service
