/// @file auth_server_integration_test.cpp
/// @brief Integration tests for AuthServer: multi-device sessions, token
///        lifecycle, and cross-user isolation.
///
/// @see SRS-SVC-001

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_database.hpp"
#include "cgs/service/auth_server.hpp"
#include "cgs/service/auth_types.hpp"
#include "cgs/service/token_blacklist.hpp"
#include "cgs/service/token_store.hpp"
#include "cgs/service/user_repository.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace cgs::service;
using cgs::foundation::ErrorCode;

// =============================================================================
// Integration fixture: AuthServer full lifecycle
// =============================================================================

class AuthServerIntegrationTest : public ::testing::Test {
protected:
    void SetUp() override {
        userRepo_ = std::make_shared<InMemoryUserRepository>();
        tokenStore_ = std::make_shared<InMemoryTokenStore>();

        AuthConfig config;
        config.signingKey = "integration-test-key-at-least-32-bytes-long!";
        config.accessTokenExpiry = std::chrono::seconds{600};
        config.refreshTokenExpiry = std::chrono::seconds{3600};
        config.minPasswordLength = 8;
        config.rateLimitMaxAttempts = 1000;
        config.rateLimitWindow = std::chrono::seconds{60};

        server_ = std::make_unique<AuthServer>(std::move(config), userRepo_, tokenStore_);
    }

    /// Register a user and return the record id.
    uint64_t registerUser(const std::string& username,
                          const std::string& email,
                          const std::string& password) {
        auto result = server_->registerUser({username, email, password});
        EXPECT_TRUE(result.is_ok());
        return result.is_ok() ? result.value().id : 0;
    }

    /// Login and return the full TokenPair.
    TokenPair loginUser(const std::string& username,
                        const std::string& password,
                        const std::string& ip = "127.0.0.1") {
        auto result = server_->login(username, password, ip);
        EXPECT_TRUE(result.is_ok());
        return result.is_ok() ? std::move(result.value()) : TokenPair{};
    }

    std::shared_ptr<InMemoryUserRepository> userRepo_;
    std::shared_ptr<InMemoryTokenStore> tokenStore_;
    std::unique_ptr<AuthServer> server_;
};

// =============================================================================
// Multi-device session management (SRS-SVC-001.5)
// =============================================================================

TEST_F(AuthServerIntegrationTest, MultiDeviceLogoutRevokesAllSessions) {
    registerUser("alice", "alice@example.com", "AlicePass1!");

    // Simulate 5 concurrent device sessions.
    constexpr std::size_t kDevices = 5;
    std::vector<TokenPair> sessions;
    sessions.reserve(kDevices);
    for (std::size_t i = 0; i < kDevices; ++i) {
        sessions.push_back(loginUser("alice", "AlicePass1!", "10.0.0." + std::to_string(i)));
    }

    // All access tokens should be valid.
    for (const auto& s : sessions) {
        auto v = server_->validateToken(s.accessToken);
        EXPECT_TRUE(v.is_ok()) << "session access token should be valid";
    }

    // Logout from the first device.
    auto logoutResult = server_->logout(sessions[0].refreshToken);
    ASSERT_TRUE(logoutResult.is_ok());

    // ALL refresh tokens should be revoked (all-device logout).
    for (std::size_t i = 0; i < kDevices; ++i) {
        auto r = server_->refreshToken(sessions[i].refreshToken);
        EXPECT_TRUE(r.is_err()) << "device " << i << " refresh token should be revoked";
        EXPECT_EQ(cgs::foundation::errorCode(r.error()), ErrorCode::TokenRevoked);
    }
}

// =============================================================================
// Cross-user isolation during logout
// =============================================================================

TEST_F(AuthServerIntegrationTest, LogoutIsolationAcrossUsers) {
    registerUser("alice", "alice@example.com", "AlicePass1!");
    registerUser("bob", "bob@example.com", "BobPass123!");
    registerUser("carol", "carol@example.com", "CarolPw1!");

    auto aliceSession = loginUser("alice", "AlicePass1!", "10.0.0.1");
    auto bobSession = loginUser("bob", "BobPass123!", "10.0.0.2");
    auto carolSession = loginUser("carol", "CarolPw1!", "10.0.0.3");

    // Alice logs out.
    auto logoutResult = server_->logout(aliceSession.refreshToken);
    ASSERT_TRUE(logoutResult.is_ok());

    // Alice's token is revoked.
    auto aliceRefresh = server_->refreshToken(aliceSession.refreshToken);
    EXPECT_TRUE(aliceRefresh.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(aliceRefresh.error()), ErrorCode::TokenRevoked);

    // Bob and Carol remain unaffected.
    auto bobRefresh = server_->refreshToken(bobSession.refreshToken);
    EXPECT_TRUE(bobRefresh.is_ok()) << "bob should not be affected";

    auto carolRefresh = server_->refreshToken(carolSession.refreshToken);
    EXPECT_TRUE(carolRefresh.is_ok()) << "carol should not be affected";
}

// =============================================================================
// Full lifecycle: register → multi-login → refresh → revoke → logout
// =============================================================================

TEST_F(AuthServerIntegrationTest, FullTokenLifecycle) {
    // 1. Register.
    registerUser("dave", "dave@example.com", "DavePass1!");

    // 2. Login from two devices.
    auto device1 = loginUser("dave", "DavePass1!", "10.0.0.1");
    auto device2 = loginUser("dave", "DavePass1!", "10.0.0.2");

    // 3. Refresh device1's token.
    auto refreshed = server_->refreshToken(device1.refreshToken);
    ASSERT_TRUE(refreshed.is_ok());

    // 4. Old refresh token (device1) is rotated — can't reuse.
    auto reuse = server_->refreshToken(device1.refreshToken);
    EXPECT_TRUE(reuse.is_err());

    // 5. New refreshed token and device2 are still valid.
    auto v1 = server_->validateToken(refreshed.value().accessToken);
    auto v2 = server_->validateToken(device2.accessToken);
    EXPECT_TRUE(v1.is_ok());
    EXPECT_TRUE(v2.is_ok());

    // 6. Revoke the new access token from device1.
    auto revokeResult = server_->revokeAccessToken(refreshed.value().accessToken);
    ASSERT_TRUE(revokeResult.is_ok());

    // 7. Revoked access token fails validation.
    auto revokedCheck = server_->validateToken(refreshed.value().accessToken);
    EXPECT_TRUE(revokedCheck.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(revokedCheck.error()), ErrorCode::TokenRevoked);

    // 8. Device2's access token is still valid.
    auto v3 = server_->validateToken(device2.accessToken);
    EXPECT_TRUE(v3.is_ok());

    // 9. Logout from device2 — all remaining sessions revoked.
    auto logoutResult = server_->logout(device2.refreshToken);
    ASSERT_TRUE(logoutResult.is_ok());

    // 10. Neither device can refresh.
    auto r1 = server_->refreshToken(refreshed.value().refreshToken);
    auto r2 = server_->refreshToken(device2.refreshToken);
    EXPECT_TRUE(r1.is_err());
    EXPECT_TRUE(r2.is_err());
}

// =============================================================================
// Concurrent registrations — unique IDs
// =============================================================================

TEST_F(AuthServerIntegrationTest, BulkRegistrationUniqueIds) {
    constexpr std::size_t kUsers = 20;
    std::vector<uint64_t> ids;
    ids.reserve(kUsers);

    for (std::size_t i = 0; i < kUsers; ++i) {
        auto name = "user" + std::to_string(i);
        auto email = name + "@test.com";
        ids.push_back(registerUser(name, email, "BulkPass1!"));
    }

    // All IDs should be unique.
    std::sort(ids.begin(), ids.end());
    auto dup = std::adjacent_find(ids.begin(), ids.end());
    EXPECT_EQ(dup, ids.end()) << "all user IDs should be unique";
}

// =============================================================================
// Re-login after logout
// =============================================================================

TEST_F(AuthServerIntegrationTest, ReLoginAfterLogout) {
    registerUser("eve", "eve@example.com", "EvePass12!");

    // First session.
    auto firstSession = loginUser("eve", "EvePass12!", "10.0.0.1");

    // Logout.
    auto logoutResult = server_->logout(firstSession.refreshToken);
    ASSERT_TRUE(logoutResult.is_ok());

    // Re-login should succeed.
    auto secondSession = loginUser("eve", "EvePass12!", "10.0.0.2");
    EXPECT_FALSE(secondSession.accessToken.empty());
    EXPECT_FALSE(secondSession.refreshToken.empty());

    // New session tokens should work.
    auto v = server_->validateToken(secondSession.accessToken);
    EXPECT_TRUE(v.is_ok());
    EXPECT_EQ(v.value().username, "eve");

    auto r = server_->refreshToken(secondSession.refreshToken);
    EXPECT_TRUE(r.is_ok());
}

// =============================================================================
// Persistent SQLite Auth Repositories (M9): Restart durability & revocation
// =============================================================================

class DatabaseAuthPersistenceTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto suffix =
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        dbPath_ = std::filesystem::temp_directory_path() / ("cgs_auth_db_test_" + suffix + ".db");
        std::error_code ec;
        std::filesystem::remove(dbPath_, ec);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove(dbPath_, ec);
        std::filesystem::remove(dbPath_.string() + "-wal", ec);
        std::filesystem::remove(dbPath_.string() + "-shm", ec);
    }

    cgs::foundation::DatabaseConfig makeDbConfig() const {
        cgs::foundation::DatabaseConfig cfg;
        cfg.connectionString = dbPath_.string();
        cfg.dbType = cgs::foundation::DatabaseType::SQLite;
        cfg.minConnections = 1;
        cfg.maxConnections = 4;
        cfg.connectionTimeout = std::chrono::seconds(5);
        return cfg;
    }

    AuthConfig makeAuthConfig() const {
        AuthConfig cfg;
        cfg.signingKey = "persistent-auth-test-key-at-least-32-bytes!";
        cfg.accessTokenExpiry = std::chrono::seconds{600};
        cfg.refreshTokenExpiry = std::chrono::seconds{3600};
        cfg.minPasswordLength = 8;
        cfg.rateLimitMaxAttempts = 100;
        cfg.rateLimitWindow = std::chrono::seconds{60};
        return cfg;
    }

    std::filesystem::path dbPath_;
};

TEST_F(DatabaseAuthPersistenceTest, UsersAndTokensSurviveServerRestart) {
    std::string aliceActiveRefresh;
    std::string bobRevokedRefresh;

    // Session 1: register users, update roles, issue and revoke tokens.
    {
        auto db = std::make_shared<cgs::foundation::GameDatabase>();
        ASSERT_TRUE(db->connect(makeDbConfig()).is_ok());

        auto userRepo = std::make_shared<DatabaseUserRepository>(db);
        auto tokenStore = std::make_shared<DatabaseTokenStore>(db);
        ASSERT_TRUE(userRepo->initializeSchema().is_ok());
        ASSERT_TRUE(tokenStore->initializeSchema().is_ok());

        AuthServer auth(makeAuthConfig(), userRepo, tokenStore);

        auto aliceReg = auth.registerUser({"alice", "alice@cgs.dev", "AlicePass1!"});
        ASSERT_TRUE(aliceReg.is_ok());
        EXPECT_GT(aliceReg.value().id, 0u);

        auto dupReg = auth.registerUser({"alice", "other@cgs.dev", "AlicePass1!"});
        EXPECT_TRUE(dupReg.is_err());

        auto aliceLoaded = userRepo->findByUsername("alice");
        ASSERT_TRUE(aliceLoaded.has_value());
        aliceLoaded->roles = {"player", "guild_leader"};
        EXPECT_TRUE(userRepo->update(*aliceLoaded));

        UserRecord missingUser;
        missingUser.id = 999999;
        missingUser.username = "nobody";
        EXPECT_FALSE(userRepo->update(missingUser));

        auto bobReg = auth.registerUser({"bob", "bob@cgs.dev", "BobPass123!"});
        ASSERT_TRUE(bobReg.is_ok());

        auto aliceLogin = auth.login("alice", "AlicePass1!", "127.0.0.1");
        ASSERT_TRUE(aliceLogin.is_ok());
        aliceActiveRefresh = aliceLogin.value().refreshToken;

        auto bobLogin = auth.login("bob", "BobPass123!", "127.0.0.2");
        ASSERT_TRUE(bobLogin.is_ok());
        bobRevokedRefresh = bobLogin.value().refreshToken;
        ASSERT_TRUE(auth.logout(bobRevokedRefresh).is_ok());

        // Revoking a nonexistent token returns false.
        EXPECT_FALSE(tokenStore->revoke("nonexistent-token"));

        db->disconnect();
    }

    // Session 2: reopen the same SQLite database file from scratch.
    {
        auto db = std::make_shared<cgs::foundation::GameDatabase>();
        ASSERT_TRUE(db->connect(makeDbConfig()).is_ok());

        auto userRepo = std::make_shared<DatabaseUserRepository>(db);
        auto tokenStore = std::make_shared<DatabaseTokenStore>(db);
        ASSERT_TRUE(userRepo->initializeSchema().is_ok());
        ASSERT_TRUE(tokenStore->initializeSchema().is_ok());

        auto aliceFound = userRepo->findByEmail("alice@cgs.dev");
        ASSERT_TRUE(aliceFound.has_value());
        EXPECT_EQ(aliceFound->username, "alice");
        ASSERT_EQ(aliceFound->roles.size(), 2u);
        EXPECT_EQ(aliceFound->roles[0], "player");
        EXPECT_EQ(aliceFound->roles[1], "guild_leader");

        AuthServer restartedAuth(makeAuthConfig(), userRepo, tokenStore);

        // Existing user can log in after restart.
        auto relogin = restartedAuth.login("alice", "AlicePass1!", "127.0.0.3");
        ASSERT_TRUE(relogin.is_ok());
        auto claims = restartedAuth.validateToken(relogin.value().accessToken);
        ASSERT_TRUE(claims.is_ok());
        EXPECT_EQ(claims.value().username, "alice");

        // Unrevoked refresh token issued before restart still refreshes cleanly.
        auto refreshed = restartedAuth.refreshToken(aliceActiveRefresh);
        ASSERT_TRUE(refreshed.is_ok());

        // Revoked refresh token stays revoked across restart.
        auto revokedRes = restartedAuth.refreshToken(bobRevokedRefresh);
        ASSERT_TRUE(revokedRes.is_err());
        EXPECT_EQ(cgs::foundation::errorCode(revokedRes.error()), ErrorCode::TokenRevoked);

        // removeExpired cleans up revoked/expired records.
        tokenStore->removeExpired();
        EXPECT_FALSE(tokenStore->find(bobRevokedRefresh).has_value());

        db->disconnect();
    }
}

TEST_F(DatabaseAuthPersistenceTest, MultiInstanceBlacklistRevocationShared) {
    auto dbA = std::make_shared<cgs::foundation::GameDatabase>();
    auto dbB = std::make_shared<cgs::foundation::GameDatabase>();
    ASSERT_TRUE(dbA->connect(makeDbConfig()).is_ok());
    ASSERT_TRUE(dbB->connect(makeDbConfig()).is_ok());
    (void)dbA->execute("PRAGMA journal_mode=WAL; PRAGMA busy_timeout=5000;");
    (void)dbB->execute("PRAGMA busy_timeout=5000;");

    auto usersA = std::make_shared<DatabaseUserRepository>(dbA);
    auto tokensA = std::make_shared<DatabaseTokenStore>(dbA);
    auto blA = std::make_shared<DatabaseTokenBlacklist>(dbA, std::chrono::seconds{2});
    ASSERT_TRUE(usersA->initializeSchema().is_ok());
    ASSERT_TRUE(tokensA->initializeSchema().is_ok());
    ASSERT_TRUE(blA->initializeSchema().is_ok());

    auto usersB = std::make_shared<DatabaseUserRepository>(dbB);
    auto tokensB = std::make_shared<DatabaseTokenStore>(dbB);
    auto blB = std::make_shared<DatabaseTokenBlacklist>(dbB, std::chrono::seconds{2});

    AuthServer authA(makeAuthConfig(), usersA, tokensA, blA);
    AuthServer authB(makeAuthConfig(), usersB, tokensB, blB);

    ASSERT_TRUE(authA.registerUser({"shareduser", "shared@cgs.dev", "SharedPass1!"}).is_ok());
    auto loginRes = authA.login("shareduser", "SharedPass1!", "127.0.0.1");
    ASSERT_TRUE(loginRes.is_ok());
    const std::string accessToken = loginRes.value().accessToken;

    // Pod B validates the token before revocation (ensuring no stale negative cache).
    ASSERT_TRUE(authB.validateToken(accessToken).is_ok());

    // Pod A revokes the access token into the shared database blacklist.
    ASSERT_TRUE(authA.revokeAccessToken(accessToken).is_ok());

    // Pod B must immediately observe revocation across shared DB state.
    auto checkB = authB.validateToken(accessToken);
    ASSERT_TRUE(checkB.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(checkB.error()), ErrorCode::TokenRevoked);

    dbB->disconnect();
    dbA->disconnect();
}

TEST_F(DatabaseAuthPersistenceTest, CleanupSchedulerPurgesExpiredRows) {
    auto db = std::make_shared<cgs::foundation::GameDatabase>();
    ASSERT_TRUE(db->connect(makeDbConfig()).is_ok());

    auto userRepo = std::make_shared<DatabaseUserRepository>(db);
    auto tokenStore = std::make_shared<DatabaseTokenStore>(db);
    auto blacklist = std::make_shared<DatabaseTokenBlacklist>(db, std::chrono::seconds{1});
    ASSERT_TRUE(userRepo->initializeSchema().is_ok());
    ASSERT_TRUE(tokenStore->initializeSchema().is_ok());
    ASSERT_TRUE(blacklist->initializeSchema().is_ok());

    const auto now = std::chrono::system_clock::now();
    tokenStore->store({"expired-refresh-token", 101, now - std::chrono::seconds{5}, false});
    tokenStore->store({"active-refresh-token", 101, now + std::chrono::seconds{300}, false});

    blacklist->revoke("expired-jti", now - std::chrono::seconds{5});
    blacklist->revoke("active-jti", now + std::chrono::seconds{300});

    AuthServer auth(makeAuthConfig(), userRepo, tokenStore, blacklist);
    auth.startCleanupScheduler(std::chrono::milliseconds{25});

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (std::chrono::steady_clock::now() < deadline) {
        if (blacklist->size() == 1u && !tokenStore->find("expired-refresh-token").has_value()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }

    auth.stopCleanupScheduler();

    EXPECT_FALSE(tokenStore->find("expired-refresh-token").has_value());
    EXPECT_TRUE(tokenStore->find("active-refresh-token").has_value());
    EXPECT_EQ(blacklist->size(), 1u);
    EXPECT_TRUE(blacklist->isRevoked("active-jti"));

    db->disconnect();
}
