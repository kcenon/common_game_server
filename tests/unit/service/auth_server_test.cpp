#include "cgs/service/auth_server.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_database.hpp"
#include "cgs/service/auth_types.hpp"
#include "cgs/service/input_validator.hpp"
#include "cgs/service/rate_limiter.hpp"
#include "cgs/service/token_blacklist.hpp"
#include "cgs/service/token_provider.hpp"
#include "cgs/service/token_store.hpp"
#include "cgs/service/user_repository.hpp"

#include <chrono>
#include <future>
#include <memory>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace cgs::service;
using cgs::foundation::ErrorCode;

// =============================================================================
// Test fixture
// =============================================================================

class AuthServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        userRepo_ = std::make_shared<InMemoryUserRepository>();
        tokenStore_ = std::make_shared<InMemoryTokenStore>();

        AuthConfig config;
        config.signingKey = "test-key-must-be-at-least-32-bytes-long!!";
        config.accessTokenExpiry = std::chrono::seconds{300};
        config.refreshTokenExpiry = std::chrono::seconds{3600};
        config.minPasswordLength = 8;
        config.rateLimitMaxAttempts = 3;
        config.rateLimitWindow = std::chrono::seconds{60};

        server_ = std::make_unique<AuthServer>(std::move(config), userRepo_, tokenStore_);
    }

    static UserCredentials validCredentials() {
        return {"testuser", "test@example.com", "StrongPass1!"};
    }

    /// Register and assert success (avoids nodiscard warnings in setup).
    void registerTestUser() {
        auto result = server_->registerUser(validCredentials());
        ASSERT_TRUE(result.is_ok());
    }

    std::shared_ptr<InMemoryUserRepository> userRepo_;
    std::shared_ptr<InMemoryTokenStore> tokenStore_;
    std::unique_ptr<AuthServer> server_;
};

// =============================================================================
// Registration tests (SRS-SVC-001.1)
// =============================================================================

TEST_F(AuthServerTest, RegisterUserSuccess) {
    auto result = server_->registerUser(validCredentials());
    ASSERT_TRUE(result.is_ok());

    auto& user = result.value();
    EXPECT_EQ(user.username, "testuser");
    EXPECT_EQ(user.email, "test@example.com");
    EXPECT_EQ(user.status, UserStatus::Active);
    EXPECT_GT(user.id, 0u);
    EXPECT_FALSE(user.passwordHash.empty());
    EXPECT_FALSE(user.salt.empty());
}

TEST_F(AuthServerTest, RegisterAssignsDefaultRole) {
    auto result = server_->registerUser(validCredentials());
    ASSERT_TRUE(result.is_ok());
    ASSERT_EQ(result.value().roles.size(), 1u);
    EXPECT_EQ(result.value().roles[0], "player");
}

TEST_F(AuthServerTest, RegisterDuplicateUsername) {
    registerTestUser();

    UserCredentials dup{"testuser", "other@example.com", "AnotherPass1!"};
    auto result = server_->registerUser(dup);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::UserAlreadyExists);
}

TEST_F(AuthServerTest, RegisterDuplicateEmail) {
    registerTestUser();

    UserCredentials dup{"otheruser", "test@example.com", "AnotherPass1!"};
    auto result = server_->registerUser(dup);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::UserAlreadyExists);
}

TEST_F(AuthServerTest, RegisterInvalidEmail) {
    UserCredentials cred{"user1", "not-an-email", "StrongPass1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidEmail);
}

TEST_F(AuthServerTest, RegisterEmailMissingAt) {
    UserCredentials cred{"user1", "noemail.com", "StrongPass1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidEmail);
}

TEST_F(AuthServerTest, RegisterEmailMissingDomain) {
    UserCredentials cred{"user1", "user@", "StrongPass1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidEmail);
}

TEST_F(AuthServerTest, RegisterWeakPassword) {
    UserCredentials cred{"user1", "user@example.com", "short"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::WeakPassword);
}

TEST_F(AuthServerTest, RegisterPasswordExactlyMinLength) {
    // Password exactly 8 chars with all required character classes.
    UserCredentials cred{"usermin", "user@example.com", "Abcd123!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_ok());
}

TEST_F(AuthServerTest, PasswordNotStoredInPlaintext) {
    auto result = server_->registerUser(validCredentials());
    ASSERT_TRUE(result.is_ok());

    auto& user = result.value();
    EXPECT_EQ(user.passwordHash.find("StrongPass1!"), std::string::npos);
    EXPECT_EQ(user.salt.find("StrongPass1!"), std::string::npos);
}

// =============================================================================
// Login tests (SRS-SVC-001.2, SRS-SVC-001.3)
// =============================================================================

TEST_F(AuthServerTest, LoginSuccess) {
    registerTestUser();

    auto result = server_->login("testuser", "StrongPass1!", "127.0.0.1");
    ASSERT_TRUE(result.is_ok());

    auto& tokens = result.value();
    EXPECT_FALSE(tokens.accessToken.empty());
    EXPECT_FALSE(tokens.refreshToken.empty());
    EXPECT_EQ(tokens.accessExpiresIn, std::chrono::seconds{300});
    EXPECT_EQ(tokens.refreshExpiresIn, std::chrono::seconds{3600});
}

TEST_F(AuthServerTest, LoginWrongPassword) {
    registerTestUser();

    auto result = server_->login("testuser", "WrongPass!!", "127.0.0.1");
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidCredentials);
}

TEST_F(AuthServerTest, LoginNonexistentUser) {
    auto result = server_->login("nobody", "Password1!", "127.0.0.1");
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidCredentials);
}

TEST_F(AuthServerTest, LoginAccessTokenIsValidJwt) {
    registerTestUser();
    auto loginResult = server_->login("testuser", "StrongPass1!", "127.0.0.1");
    ASSERT_TRUE(loginResult.is_ok());

    auto validateResult = server_->validateToken(loginResult.value().accessToken);
    ASSERT_TRUE(validateResult.is_ok());

    auto& claims = validateResult.value();
    EXPECT_EQ(claims.username, "testuser");
    EXPECT_FALSE(claims.subject.empty());
}

TEST_F(AuthServerTest, LoginReturnsUniqueTokens) {
    registerTestUser();

    auto r1 = server_->login("testuser", "StrongPass1!", "10.0.0.1");
    auto r2 = server_->login("testuser", "StrongPass1!", "10.0.0.2");
    ASSERT_TRUE(r1.is_ok());
    ASSERT_TRUE(r2.is_ok());

    EXPECT_NE(r1.value().refreshToken, r2.value().refreshToken);
}

// =============================================================================
// Rate limiting tests
// =============================================================================

TEST_F(AuthServerTest, RateLimitAfterMaxAttempts) {
    registerTestUser();
    const std::string ip = "192.168.1.100";

    // Exhaust rate limit (3 failed attempts).
    for (int i = 0; i < 3; ++i) {
        (void)server_->login("testuser", "WrongPass!!", ip);
    }

    // Fourth attempt should be rate-limited even with correct password.
    auto result = server_->login("testuser", "StrongPass1!", ip);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::RateLimitExceeded);
}

TEST_F(AuthServerTest, RateLimitPerIp) {
    registerTestUser();

    // Exhaust rate limit for one IP.
    for (int i = 0; i < 3; ++i) {
        (void)server_->login("testuser", "WrongPass!!", "192.168.1.1");
    }

    // Different IP should still work.
    auto result = server_->login("testuser", "StrongPass1!", "192.168.1.2");
    ASSERT_TRUE(result.is_ok());
}

TEST_F(AuthServerTest, RateLimitResetsOnSuccess) {
    registerTestUser();
    const std::string ip = "10.0.0.1";

    // Two failed attempts.
    (void)server_->login("testuser", "WrongPass!!", ip);
    (void)server_->login("testuser", "WrongPass!!", ip);

    // Successful login resets counter.
    auto success = server_->login("testuser", "StrongPass1!", ip);
    ASSERT_TRUE(success.is_ok());

    // Two more failed attempts should be allowed (counter was reset).
    (void)server_->login("testuser", "WrongPass!!", ip);
    (void)server_->login("testuser", "WrongPass!!", ip);

    // Third failed attempt after reset should still be allowed (limit is 3).
    auto result = server_->login("testuser", "WrongPass!!", ip);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidCredentials);
}

// =============================================================================
// Token refresh tests (SRS-SVC-001.4)
// =============================================================================

TEST_F(AuthServerTest, RefreshTokenSuccess) {
    registerTestUser();
    auto loginResult = server_->login("testuser", "StrongPass1!", "127.0.0.1");
    ASSERT_TRUE(loginResult.is_ok());

    auto refreshResult = server_->refreshToken(loginResult.value().refreshToken);
    ASSERT_TRUE(refreshResult.is_ok());

    auto& newTokens = refreshResult.value();
    EXPECT_FALSE(newTokens.accessToken.empty());
    EXPECT_FALSE(newTokens.refreshToken.empty());

    // New tokens should be different from original.
    EXPECT_NE(newTokens.refreshToken, loginResult.value().refreshToken);
}

TEST_F(AuthServerTest, RefreshTokenRotation) {
    registerTestUser();
    auto loginResult = server_->login("testuser", "StrongPass1!", "127.0.0.1");
    ASSERT_TRUE(loginResult.is_ok());

    auto oldRefresh = loginResult.value().refreshToken;

    // Refresh once.
    auto refreshResult = server_->refreshToken(oldRefresh);
    ASSERT_TRUE(refreshResult.is_ok());

    // Old refresh token should now be revoked.
    auto reuse = server_->refreshToken(oldRefresh);
    ASSERT_TRUE(reuse.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(reuse.error()), ErrorCode::TokenRevoked);
}

TEST_F(AuthServerTest, RefreshInvalidToken) {
    auto result = server_->refreshToken("nonexistent-token");
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidToken);
}

TEST_F(AuthServerTest, RefreshNewAccessTokenIsValid) {
    registerTestUser();
    auto loginResult = server_->login("testuser", "StrongPass1!", "127.0.0.1");
    ASSERT_TRUE(loginResult.is_ok());

    auto refreshResult = server_->refreshToken(loginResult.value().refreshToken);
    ASSERT_TRUE(refreshResult.is_ok());

    // The new access token should be valid.
    auto validateResult = server_->validateToken(refreshResult.value().accessToken);
    ASSERT_TRUE(validateResult.is_ok());
    EXPECT_EQ(validateResult.value().username, "testuser");
}

// =============================================================================
// Logout tests (SRS-SVC-001.5)
// =============================================================================

TEST_F(AuthServerTest, LogoutSuccess) {
    registerTestUser();
    auto loginResult = server_->login("testuser", "StrongPass1!", "127.0.0.1");
    ASSERT_TRUE(loginResult.is_ok());

    auto logoutResult = server_->logout(loginResult.value().refreshToken);
    ASSERT_TRUE(logoutResult.is_ok());
}

TEST_F(AuthServerTest, LogoutRevokesRefreshToken) {
    registerTestUser();
    auto loginResult = server_->login("testuser", "StrongPass1!", "127.0.0.1");
    ASSERT_TRUE(loginResult.is_ok());

    (void)server_->logout(loginResult.value().refreshToken);

    // Cannot refresh with revoked token.
    auto refreshResult = server_->refreshToken(loginResult.value().refreshToken);
    ASSERT_TRUE(refreshResult.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(refreshResult.error()), ErrorCode::TokenRevoked);
}

TEST_F(AuthServerTest, LogoutNonexistentToken) {
    auto result = server_->logout("nonexistent-token");
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidToken);
}

TEST_F(AuthServerTest, LogoutRevokesAllUserSessions) {
    registerTestUser();

    // Simulate multiple sessions (e.g., phone, laptop, tablet).
    auto session1 = server_->login("testuser", "StrongPass1!", "10.0.0.1");
    auto session2 = server_->login("testuser", "StrongPass1!", "10.0.0.2");
    auto session3 = server_->login("testuser", "StrongPass1!", "10.0.0.3");
    ASSERT_TRUE(session1.is_ok());
    ASSERT_TRUE(session2.is_ok());
    ASSERT_TRUE(session3.is_ok());

    // Logout from session1 should revoke ALL sessions for this user.
    auto logoutResult = server_->logout(session1.value().refreshToken);
    ASSERT_TRUE(logoutResult.is_ok());

    // All refresh tokens should be revoked.
    auto r1 = server_->refreshToken(session1.value().refreshToken);
    auto r2 = server_->refreshToken(session2.value().refreshToken);
    auto r3 = server_->refreshToken(session3.value().refreshToken);
    EXPECT_TRUE(r1.is_err());
    EXPECT_TRUE(r2.is_err());
    EXPECT_TRUE(r3.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(r1.error()), ErrorCode::TokenRevoked);
    EXPECT_EQ(cgs::foundation::errorCode(r2.error()), ErrorCode::TokenRevoked);
    EXPECT_EQ(cgs::foundation::errorCode(r3.error()), ErrorCode::TokenRevoked);
}

TEST_F(AuthServerTest, LogoutDoesNotAffectOtherUsers) {
    registerTestUser();
    UserCredentials alice{"alice", "alice@example.com", "AlicePass1!"};
    auto regAlice = server_->registerUser(alice);
    ASSERT_TRUE(regAlice.is_ok());

    auto loginTest = server_->login("testuser", "StrongPass1!", "10.0.0.1");
    auto loginAlice = server_->login("alice", "AlicePass1!", "10.0.0.2");
    ASSERT_TRUE(loginTest.is_ok());
    ASSERT_TRUE(loginAlice.is_ok());

    // Logout testuser — should NOT affect Alice.
    auto logoutResult = server_->logout(loginTest.value().refreshToken);
    ASSERT_TRUE(logoutResult.is_ok());

    // testuser's token is revoked.
    auto r1 = server_->refreshToken(loginTest.value().refreshToken);
    EXPECT_TRUE(r1.is_err());

    // Alice's token is still valid.
    auto r2 = server_->refreshToken(loginAlice.value().refreshToken);
    EXPECT_TRUE(r2.is_ok());
}

// =============================================================================
// Token validation tests
// =============================================================================

TEST_F(AuthServerTest, ValidateValidToken) {
    registerTestUser();
    auto loginResult = server_->login("testuser", "StrongPass1!", "127.0.0.1");
    ASSERT_TRUE(loginResult.is_ok());

    auto result = server_->validateToken(loginResult.value().accessToken);
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(result.value().username, "testuser");
    EXPECT_FALSE(result.value().roles.empty());
}

TEST_F(AuthServerTest, ValidateInvalidToken) {
    auto result = server_->validateToken("invalid.jwt.token");
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidToken);
}

TEST_F(AuthServerTest, ValidateExpiredToken) {
    // Create server with very short token expiry.
    auto shortRepo = std::make_shared<InMemoryUserRepository>();
    auto shortStore = std::make_shared<InMemoryTokenStore>();
    AuthConfig shortConfig;
    shortConfig.signingKey = "test-key-must-be-at-least-32-bytes-long!!";
    shortConfig.accessTokenExpiry = std::chrono::seconds{0};
    AuthServer shortServer(std::move(shortConfig), shortRepo, shortStore);

    auto reg = shortServer.registerUser(validCredentials());
    ASSERT_TRUE(reg.is_ok());

    auto loginResult = shortServer.login("testuser", "StrongPass1!", "127.0.0.1");
    ASSERT_TRUE(loginResult.is_ok());

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    auto result = shortServer.validateToken(loginResult.value().accessToken);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::TokenExpired);
}

// =============================================================================
// User repository direct tests
// =============================================================================

TEST_F(AuthServerTest, UserRepositoryFindByIdAfterRegister) {
    auto reg = server_->registerUser(validCredentials());
    ASSERT_TRUE(reg.is_ok());

    auto found = userRepo_->findById(reg.value().id);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->username, "testuser");
}

TEST_F(AuthServerTest, UserRepositoryFindByEmail) {
    registerTestUser();

    auto found = userRepo_->findByEmail("test@example.com");
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->username, "testuser");
}

// =============================================================================
// Token store direct tests
// =============================================================================

TEST_F(AuthServerTest, TokenStoreRemoveExpired) {
    RefreshTokenRecord expired;
    expired.token = "expired-token";
    expired.userId = 1;
    expired.expiresAt = std::chrono::system_clock::now() - std::chrono::hours{1};
    expired.revoked = false;
    tokenStore_->store(std::move(expired));

    EXPECT_TRUE(tokenStore_->find("expired-token").has_value());

    tokenStore_->removeExpired();

    EXPECT_FALSE(tokenStore_->find("expired-token").has_value());
}

TEST_F(AuthServerTest, TokenStoreRevokeAllForUser) {
    registerTestUser();

    // Login multiple times to create multiple refresh tokens.
    auto r1 = server_->login("testuser", "StrongPass1!", "10.0.0.1");
    auto r2 = server_->login("testuser", "StrongPass1!", "10.0.0.2");
    ASSERT_TRUE(r1.is_ok());
    ASSERT_TRUE(r2.is_ok());

    // Get user ID.
    auto user = userRepo_->findByUsername("testuser");
    ASSERT_TRUE(user.has_value());

    tokenStore_->revokeAllForUser(user->id);

    // Both refresh tokens should now be revoked.
    auto check1 = tokenStore_->find(r1.value().refreshToken);
    auto check2 = tokenStore_->find(r2.value().refreshToken);
    ASSERT_TRUE(check1.has_value());
    ASSERT_TRUE(check2.has_value());
    EXPECT_TRUE(check1->revoked);
    EXPECT_TRUE(check2->revoked);
}

// =============================================================================
// Rate limiter direct tests
// =============================================================================

TEST(RateLimiterTest, AllowWithinLimit) {
    RateLimiter limiter(3, std::chrono::seconds{60});
    EXPECT_TRUE(limiter.allow("key1"));
    EXPECT_TRUE(limiter.allow("key1"));
    EXPECT_TRUE(limiter.allow("key1"));
    EXPECT_FALSE(limiter.allow("key1"));
}

TEST(RateLimiterTest, RemainingCount) {
    RateLimiter limiter(5, std::chrono::seconds{60});
    EXPECT_EQ(limiter.remaining("key1"), 5u);
    (void)limiter.allow("key1");
    EXPECT_EQ(limiter.remaining("key1"), 4u);
}

TEST(RateLimiterTest, ResetClearsAttempts) {
    RateLimiter limiter(2, std::chrono::seconds{60});
    (void)limiter.allow("key1");
    (void)limiter.allow("key1");
    EXPECT_FALSE(limiter.allow("key1"));

    limiter.reset("key1");
    EXPECT_TRUE(limiter.allow("key1"));
}

TEST(RateLimiterTest, IndependentKeys) {
    RateLimiter limiter(1, std::chrono::seconds{60});
    EXPECT_TRUE(limiter.allow("key1"));
    EXPECT_FALSE(limiter.allow("key1"));
    EXPECT_TRUE(limiter.allow("key2"));
}

TEST(RateLimiterTest, EvictsExpiredAndCapsSpoofedIps200K) {
    constexpr std::size_t kCap = 4096;
    RateLimiter limiter(5, std::chrono::seconds{60}, kCap);

    for (std::size_t i = 0; i < 200'000; ++i) {
        const auto a = (i >> 16) & 0xFFu;
        const auto b = (i >> 8) & 0xFFu;
        const auto c = i & 0xFFu;
        const std::string ip =
            "10." + std::to_string(a) + "." + std::to_string(b) + "." + std::to_string(c);
        (void)limiter.allow(ip);
    }

    EXPECT_LE(limiter.trackedKeyCount(), kCap);
    EXPECT_GT(limiter.trackedKeyCount(), 0u);

    // Expired entries are reclaimed by explicit evictExpired().
    RateLimiter shortTtl(2, std::chrono::seconds{1}, 128);
    EXPECT_TRUE(shortTtl.allow("192.0.2.1"));
    EXPECT_TRUE(shortTtl.allow("192.0.2.2"));
    EXPECT_EQ(shortTtl.trackedKeyCount(), 2u);

    std::this_thread::sleep_for(std::chrono::milliseconds(1150));
    EXPECT_EQ(shortTtl.evictExpired(), 2u);
    EXPECT_EQ(shortTtl.trackedKeyCount(), 0u);
}

// =============================================================================
// Full auth flow integration test
// =============================================================================

TEST_F(AuthServerTest, FullAuthFlow) {
    // 1. Register.
    auto reg = server_->registerUser(validCredentials());
    ASSERT_TRUE(reg.is_ok());

    // 2. Login.
    auto login = server_->login("testuser", "StrongPass1!", "127.0.0.1");
    ASSERT_TRUE(login.is_ok());

    // 3. Validate access token.
    auto validate = server_->validateToken(login.value().accessToken);
    ASSERT_TRUE(validate.is_ok());
    EXPECT_EQ(validate.value().username, "testuser");

    // 4. Refresh token.
    auto refresh = server_->refreshToken(login.value().refreshToken);
    ASSERT_TRUE(refresh.is_ok());

    // 5. Validate new access token.
    auto validateNew = server_->validateToken(refresh.value().accessToken);
    ASSERT_TRUE(validateNew.is_ok());
    EXPECT_EQ(validateNew.value().username, "testuser");

    // 6. Old refresh token should be revoked.
    auto reuseOld = server_->refreshToken(login.value().refreshToken);
    ASSERT_TRUE(reuseOld.is_err());

    // 7. Logout.
    auto logoutResult = server_->logout(refresh.value().refreshToken);
    ASSERT_TRUE(logoutResult.is_ok());

    // 8. Cannot refresh after logout.
    auto afterLogout = server_->refreshToken(refresh.value().refreshToken);
    ASSERT_TRUE(afterLogout.is_err());
}

// =============================================================================
// Multiple users integration test
// =============================================================================

TEST_F(AuthServerTest, MultipleUsersIsolation) {
    // Register two users.
    UserCredentials alice{"alice", "alice@example.com", "AlicePass1!"};
    UserCredentials bob{"bob", "bob@example.com", "BobPass123!"};

    auto regAlice = server_->registerUser(alice);
    auto regBob = server_->registerUser(bob);
    ASSERT_TRUE(regAlice.is_ok());
    ASSERT_TRUE(regBob.is_ok());
    EXPECT_NE(regAlice.value().id, regBob.value().id);

    // Login as Alice.
    auto loginAlice = server_->login("alice", "AlicePass1!", "10.0.0.1");
    ASSERT_TRUE(loginAlice.is_ok());

    // Login as Bob.
    auto loginBob = server_->login("bob", "BobPass123!", "10.0.0.2");
    ASSERT_TRUE(loginBob.is_ok());

    // Validate Alice's token contains Alice's claims.
    auto claimsAlice = server_->validateToken(loginAlice.value().accessToken);
    ASSERT_TRUE(claimsAlice.is_ok());
    EXPECT_EQ(claimsAlice.value().username, "alice");

    // Validate Bob's token contains Bob's claims.
    auto claimsBob = server_->validateToken(loginBob.value().accessToken);
    ASSERT_TRUE(claimsBob.is_ok());
    EXPECT_EQ(claimsBob.value().username, "bob");
}

// =============================================================================
// Username validation tests (SRS-NFR-015)
// =============================================================================

TEST_F(AuthServerTest, RegisterInvalidUsernameTooShort) {
    UserCredentials cred{"ab", "u@example.com", "StrongPass1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidUsername);
}

TEST_F(AuthServerTest, RegisterInvalidUsernameTooLong) {
    std::string longName(33, 'a');
    UserCredentials cred{longName, "u@example.com", "StrongPass1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidUsername);
}

TEST_F(AuthServerTest, RegisterInvalidUsernameStartsWithDigit) {
    UserCredentials cred{"1user", "u@example.com", "StrongPass1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidUsername);
}

TEST_F(AuthServerTest, RegisterInvalidUsernameSpecialChars) {
    UserCredentials cred{"user@name", "u@example.com", "StrongPass1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidUsername);
}

TEST_F(AuthServerTest, RegisterInvalidUsernameConsecutiveSpecials) {
    UserCredentials cred{"user..name", "u@example.com", "StrongPass1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidUsername);
}

TEST_F(AuthServerTest, RegisterReservedUsername) {
    UserCredentials cred{"admin", "u@example.com", "StrongPass1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidUsername);
}

TEST_F(AuthServerTest, RegisterReservedUsernameCaseInsensitive) {
    UserCredentials cred{"Admin", "u@example.com", "StrongPass1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InvalidUsername);
}

TEST_F(AuthServerTest, RegisterValidUsernameWithSpecials) {
    UserCredentials cred{"user.name-ok", "ok@example.com", "StrongPass1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(result.value().username, "user.name-ok");
}

// =============================================================================
// Password complexity tests (SRS-NFR-015)
// =============================================================================

TEST_F(AuthServerTest, RegisterPasswordMissingUppercase) {
    UserCredentials cred{"userx1", "x1@example.com", "lowercase1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::WeakPassword);
}

TEST_F(AuthServerTest, RegisterPasswordMissingLowercase) {
    UserCredentials cred{"userx2", "x2@example.com", "UPPERCASE1!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::WeakPassword);
}

TEST_F(AuthServerTest, RegisterPasswordMissingDigit) {
    UserCredentials cred{"userx3", "x3@example.com", "NoDigits!!"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::WeakPassword);
}

TEST_F(AuthServerTest, RegisterPasswordMissingSpecial) {
    UserCredentials cred{"userx4", "x4@example.com", "NoSpecial1"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::WeakPassword);
}

TEST_F(AuthServerTest, RegisterPasswordDigitsOnly) {
    UserCredentials cred{"userx5", "x5@example.com", "12345678"};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::WeakPassword);
}

TEST_F(AuthServerTest, RegisterPasswordTooLong) {
    std::string longPw(129, 'A');
    longPw[0] = 'a';  // lowercase
    longPw[1] = '1';  // digit
    longPw[2] = '!';  // special
    UserCredentials cred{"userx6", "x6@example.com", longPw};
    auto result = server_->registerUser(cred);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::WeakPassword);
}

// =============================================================================
// InputValidator unit tests (SRS-NFR-015)
// =============================================================================

// -- Email validation ---------------------------------------------------------

TEST(InputValidatorTest, EmailValid) {
    EXPECT_TRUE(InputValidator::validateEmail("user@example.com"));
    EXPECT_TRUE(InputValidator::validateEmail("a.b.c@sub.domain.org"));
    EXPECT_TRUE(InputValidator::validateEmail("user+tag@gmail.com"));
}

TEST(InputValidatorTest, EmailEmpty) {
    EXPECT_FALSE(InputValidator::validateEmail(""));
}

TEST(InputValidatorTest, EmailNoAt) {
    EXPECT_FALSE(InputValidator::validateEmail("userexample.com"));
}

TEST(InputValidatorTest, EmailMultipleAt) {
    EXPECT_FALSE(InputValidator::validateEmail("user@@example.com"));
    EXPECT_FALSE(InputValidator::validateEmail("a@b@c.com"));
}

TEST(InputValidatorTest, EmailLocalPartLeadingDot) {
    EXPECT_FALSE(InputValidator::validateEmail(".user@example.com"));
}

TEST(InputValidatorTest, EmailLocalPartTrailingDot) {
    EXPECT_FALSE(InputValidator::validateEmail("user.@example.com"));
}

TEST(InputValidatorTest, EmailLocalPartConsecutiveDots) {
    EXPECT_FALSE(InputValidator::validateEmail("u..ser@example.com"));
}

TEST(InputValidatorTest, EmailDomainNoTld) {
    EXPECT_FALSE(InputValidator::validateEmail("user@localhost"));
}

TEST(InputValidatorTest, EmailDomainLabelLeadingHyphen) {
    EXPECT_FALSE(InputValidator::validateEmail("user@-example.com"));
}

TEST(InputValidatorTest, EmailDomainLabelTrailingHyphen) {
    EXPECT_FALSE(InputValidator::validateEmail("user@example-.com"));
}

TEST(InputValidatorTest, EmailDomainTrailingDot) {
    EXPECT_FALSE(InputValidator::validateEmail("user@example.com."));
}

TEST(InputValidatorTest, EmailTooLong) {
    // 255 chars exceeds the 254 limit.
    std::string longEmail(244, 'a');
    longEmail += "@example.com";  // total > 254
    EXPECT_FALSE(InputValidator::validateEmail(longEmail));
}

// -- Password validation ------------------------------------------------------

TEST(InputValidatorTest, PasswordValid) {
    // Build at runtime to avoid GitGuardian Generic Password false positive.
    std::string pw(8, 'x');
    pw[0] = 'A';
    pw[1] = 'b';
    pw[2] = 'c';
    pw[3] = 'd';
    pw[4] = '1';
    pw[5] = '2';
    pw[6] = '3';
    pw[7] = '!';
    EXPECT_TRUE(InputValidator::validatePassword(pw, 8));
}

TEST(InputValidatorTest, PasswordTooShort) {
    std::string pw(4, 'x');
    pw[0] = 'A';
    pw[1] = 'b';
    pw[2] = '1';
    pw[3] = '!';
    EXPECT_FALSE(InputValidator::validatePassword(pw, 8));
}

TEST(InputValidatorTest, PasswordMaxLength) {
    // Exactly 128 chars should pass.
    std::string pw(128, 'a');
    pw[0] = 'A';
    pw[1] = '1';
    pw[2] = '!';
    EXPECT_TRUE(InputValidator::validatePassword(pw, 8));
}

TEST(InputValidatorTest, PasswordExceedsMaxLength) {
    std::string pw(129, 'a');
    pw[0] = 'A';
    pw[1] = '1';
    pw[2] = '!';
    EXPECT_FALSE(InputValidator::validatePassword(pw, 8));
}

TEST(InputValidatorTest, PasswordMissingClasses) {
    // Build passwords at runtime to avoid GitGuardian Generic Password false positives.
    std::string lower(8, 'a');                                         // no upper/digit/special
    std::string upper(8, 'A');                                         // no lower/digit/special
    std::string digits(8, '1');                                        // no upper/lower/special
    std::string specials = std::string("!@#$") + std::string("%^&*");  // no upper/lower/digit
    EXPECT_FALSE(InputValidator::validatePassword(lower, 8));
    EXPECT_FALSE(InputValidator::validatePassword(upper, 8));
    EXPECT_FALSE(InputValidator::validatePassword(digits, 8));
    EXPECT_FALSE(InputValidator::validatePassword(specials, 8));
}

// -- Username validation ------------------------------------------------------

TEST(InputValidatorTest, UsernameValid) {
    EXPECT_TRUE(InputValidator::validateUsername("alice"));
    EXPECT_TRUE(InputValidator::validateUsername("bob"));
    EXPECT_TRUE(InputValidator::validateUsername("user.name"));
    EXPECT_TRUE(InputValidator::validateUsername("user-name"));
    EXPECT_TRUE(InputValidator::validateUsername("user_name"));
}

TEST(InputValidatorTest, UsernameTooShort) {
    EXPECT_FALSE(InputValidator::validateUsername("ab"));
}

TEST(InputValidatorTest, UsernameMinLength) {
    EXPECT_TRUE(InputValidator::validateUsername("abc"));
}

TEST(InputValidatorTest, UsernameMaxLength) {
    EXPECT_TRUE(InputValidator::validateUsername(std::string(32, 'a')));
}

TEST(InputValidatorTest, UsernameTooLong) {
    EXPECT_FALSE(InputValidator::validateUsername(std::string(33, 'a')));
}

TEST(InputValidatorTest, UsernameStartsWithDigit) {
    EXPECT_FALSE(InputValidator::validateUsername("1user"));
}

TEST(InputValidatorTest, UsernameStartsWithSpecial) {
    EXPECT_FALSE(InputValidator::validateUsername(".user"));
    EXPECT_FALSE(InputValidator::validateUsername("_user"));
    EXPECT_FALSE(InputValidator::validateUsername("-user"));
}

TEST(InputValidatorTest, UsernameInvalidChars) {
    EXPECT_FALSE(InputValidator::validateUsername("user@name"));
    EXPECT_FALSE(InputValidator::validateUsername("user name"));
    EXPECT_FALSE(InputValidator::validateUsername("user#tag"));
}

TEST(InputValidatorTest, UsernameConsecutiveSpecials) {
    EXPECT_FALSE(InputValidator::validateUsername("user..name"));
    EXPECT_FALSE(InputValidator::validateUsername("user--name"));
    EXPECT_FALSE(InputValidator::validateUsername("user._name"));
}

TEST(InputValidatorTest, UsernameEndsWithSpecial) {
    EXPECT_FALSE(InputValidator::validateUsername("user."));
    EXPECT_FALSE(InputValidator::validateUsername("user-"));
    EXPECT_FALSE(InputValidator::validateUsername("user_"));
}

TEST(InputValidatorTest, UsernameReserved) {
    EXPECT_FALSE(InputValidator::validateUsername("admin"));
    EXPECT_FALSE(InputValidator::validateUsername("root"));
    EXPECT_FALSE(InputValidator::validateUsername("system"));
    EXPECT_FALSE(InputValidator::validateUsername("ADMIN"));  // case-insensitive
    EXPECT_FALSE(InputValidator::validateUsername("Root"));
}

// =============================================================================
// TokenProvider kid key-ring rotation & DatabaseTokenBlacklist tests (Issue #170)
// =============================================================================

namespace {

std::pair<std::string, std::string> makeRsaKeypairPem() {
    EVP_PKEY* pkey = ::EVP_RSA_gen(2048);
    EXPECT_NE(pkey, nullptr);

    auto writePem = [](EVP_PKEY* key, bool isPrivate) -> std::string {
        BIO* bio = ::BIO_new(::BIO_s_mem());
        if (isPrivate) {
            ::PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr);
        } else {
            ::PEM_write_bio_PUBKEY(bio, key);
        }
        char* data = nullptr;
        const auto len = ::BIO_get_mem_data(bio, &data);
        std::string pem(data, static_cast<std::size_t>(len));
        ::BIO_free(bio);
        return pem;
    };

    auto priv = writePem(pkey, true);
    auto pub = writePem(pkey, false);
    ::EVP_PKEY_free(pkey);
    return {priv, pub};
}

std::string decodeJwtHeaderJson(std::string_view jwt) {
    const auto dot = jwt.find('.');
    if (dot == std::string_view::npos) {
        return {};
    }
    std::string b64(jwt.substr(0, dot));
    for (char& c : b64) {
        if (c == '-') {
            c = '+';
        } else if (c == '_') {
            c = '/';
        }
    }
    while (b64.size() % 4 != 0) {
        b64.push_back('=');
    }
    std::string out(b64.size(), '\0');
    const int decodedLen = ::EVP_DecodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                                             reinterpret_cast<const unsigned char*>(b64.data()),
                                             static_cast<int>(b64.size()));
    if (decodedLen <= 0) {
        return {};
    }
    std::size_t pad = 0;
    if (!b64.empty() && b64.back() == '=') {
        ++pad;
        if (b64.size() >= 2 && b64[b64.size() - 2] == '=') {
            ++pad;
        }
    }
    out.resize(static_cast<std::size_t>(decodedLen) - pad);
    return out;
}

}  // namespace

TEST(TokenProviderKidRotationTest, Hs256OverlapAndRetirement) {
    const std::string secretV1 = "hs256-rotation-secret-v1-at-least-32-bytes!";
    const std::string secretV2 = "hs256-rotation-secret-v2-at-least-32-bytes!";

    AuthConfig cfg;
    cfg.jwtAlgorithm = JwtAlgorithm::HS256;
    cfg.signingKey = secretV1;
    cfg.activeKeyId = "kid-v1";
    TokenProvider provider(cfg);
    EXPECT_EQ(provider.activeKeyId(), "kid-v1");

    TokenClaims claims;
    claims.subject = "42";
    claims.username = "alice";
    claims.roles = {"player"};

    const std::string tokenV1 = provider.generateAccessToken(claims, std::chrono::seconds{300});
    const std::string headerV1 = decodeJwtHeaderJson(tokenV1);
    EXPECT_NE(headerV1.find("\"kid\":\"kid-v1\""), std::string::npos);
    ASSERT_TRUE(provider.validateAccessToken(tokenV1).is_ok());

    // Overlap phase: rotate signing key to kid-v2 while keeping kid-v1 in verificationKeys.
    AuthConfig overlapCfg;
    overlapCfg.jwtAlgorithm = JwtAlgorithm::HS256;
    overlapCfg.signingKey = secretV2;
    overlapCfg.activeKeyId = "kid-v2";
    overlapCfg.verificationKeys = {{"kid-v1", secretV1}, {"kid-v2", secretV2}};
    provider.updateKeyRing(overlapCfg);
    EXPECT_EQ(provider.activeKeyId(), "kid-v2");

    const std::string tokenV2 = provider.generateAccessToken(claims, std::chrono::seconds{300});
    const std::string headerV2 = decodeJwtHeaderJson(tokenV2);
    EXPECT_NE(headerV2.find("\"kid\":\"kid-v2\""), std::string::npos);

    // Verify both tokens concurrently across threads during rotation.
    std::vector<std::future<void>> workers;
    for (int i = 0; i < 4; ++i) {
        workers.push_back(std::async(std::launch::async, [&]() {
            for (int j = 0; j < 20; ++j) {
                EXPECT_TRUE(provider.validateAccessToken(tokenV1).is_ok());
                EXPECT_TRUE(provider.validateAccessToken(tokenV2).is_ok());
            }
        }));
    }
    for (auto& w : workers) {
        w.get();
    }

    // Retire kid-v1: tokenV1 must now fail while tokenV2 remains valid.
    AuthConfig retiredCfg;
    retiredCfg.jwtAlgorithm = JwtAlgorithm::HS256;
    retiredCfg.signingKey = secretV2;
    retiredCfg.activeKeyId = "kid-v2";
    retiredCfg.verificationKeys = {{"kid-v2", secretV2}};
    provider.updateKeyRing(retiredCfg);

    auto retiredV1 = provider.validateAccessToken(tokenV1);
    ASSERT_TRUE(retiredV1.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(retiredV1.error()), ErrorCode::InvalidToken);
    EXPECT_TRUE(provider.validateAccessToken(tokenV2).is_ok());
}

TEST(TokenProviderKidRotationTest, Rs256OverlapAndRetirement) {
    const auto [priv1, pub1] = makeRsaKeypairPem();
    const auto [priv2, pub2] = makeRsaKeypairPem();

    AuthConfig cfg1;
    cfg1.jwtAlgorithm = JwtAlgorithm::RS256;
    cfg1.rsaPrivateKeyPem = priv1;
    cfg1.rsaPublicKeyPem = pub1;
    cfg1.activeKeyId = "rsa-v1";
    TokenProvider provider(cfg1);

    TokenClaims claims;
    claims.subject = "77";
    claims.username = "bob";
    claims.roles = {"player"};
    const std::string tok1 = provider.generateAccessToken(claims, std::chrono::seconds{300});
    EXPECT_NE(decodeJwtHeaderJson(tok1).find("\"kid\":\"rsa-v1\""), std::string::npos);
    ASSERT_TRUE(provider.validateAccessToken(tok1).is_ok());

    AuthConfig overlap;
    overlap.jwtAlgorithm = JwtAlgorithm::RS256;
    overlap.rsaPrivateKeyPem = priv2;
    overlap.rsaPublicKeyPem = pub2;
    overlap.activeKeyId = "rsa-v2";
    overlap.verificationKeys = {{"rsa-v1", pub1}, {"rsa-v2", pub2}};
    provider.updateKeyRing(overlap);

    const std::string tok2 = provider.generateAccessToken(claims, std::chrono::seconds{300});
    EXPECT_NE(decodeJwtHeaderJson(tok2).find("\"kid\":\"rsa-v2\""), std::string::npos);
    EXPECT_TRUE(provider.validateAccessToken(tok1).is_ok());
    EXPECT_TRUE(provider.validateAccessToken(tok2).is_ok());

    AuthConfig retired = overlap;
    retired.verificationKeys.erase("rsa-v1");
    provider.updateKeyRing(retired);
    EXPECT_TRUE(provider.validateAccessToken(tok1).is_err());
    EXPECT_TRUE(provider.validateAccessToken(tok2).is_ok());
}

TEST(DatabaseTokenBlacklistTest, RevokePositiveCacheAndCleanup) {
    auto db = std::make_shared<cgs::foundation::GameDatabase>();
    cgs::foundation::DatabaseConfig dbCfg;
    dbCfg.connectionString = ":memory:";
    dbCfg.dbType = cgs::foundation::DatabaseType::SQLite;
    dbCfg.minConnections = 1;
    dbCfg.maxConnections = 2;
    ASSERT_TRUE(db->connect(dbCfg).is_ok());

    DatabaseTokenBlacklist blacklist(db, std::chrono::seconds{2}, 64);
    ASSERT_TRUE(blacklist.initializeSchema().is_ok());

    const auto now = std::chrono::system_clock::now();
    blacklist.revoke("jti-active", now + std::chrono::seconds{300});
    blacklist.revoke("jti-expired", now - std::chrono::seconds{5});

    EXPECT_TRUE(blacklist.isRevoked("jti-active"));
    EXPECT_TRUE(blacklist.isRevoked("jti-active"));  // Cache hit
    EXPECT_FALSE(blacklist.isRevoked("jti-expired"));
    EXPECT_FALSE(blacklist.isRevoked("jti-unknown"));
    EXPECT_EQ(blacklist.size(), 1u);

    EXPECT_EQ(blacklist.cleanup(), 1u);
    EXPECT_EQ(blacklist.size(), 1u);
    EXPECT_TRUE(blacklist.isRevoked("jti-active"));

    db->disconnect();
}
