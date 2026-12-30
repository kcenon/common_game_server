/// @file main.cpp
/// @brief Auth service entry point.
///
/// Standalone executable for the authentication service exposing
/// cgs.auth.v1.AuthService over gRPC/HTTP2+TLS.

#include "cgs/foundation/config_manager.hpp"
#include "cgs/foundation/game_database.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/auth_grpc.hpp"
#include "cgs/service/auth_http_adapter.hpp"
#include "cgs/service/auth_server.hpp"
#include "cgs/service/auth_types.hpp"
#include "cgs/service/health_server.hpp"
#include "cgs/service/service_runner.hpp"
#include "cgs/service/token_blacklist.hpp"
#include "cgs/service/token_store.hpp"
#include "cgs/service/user_repository.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <string>

namespace {

cgs::service::AuthConfig buildAuthConfig(const cgs::foundation::ConfigManager& config) {
    cgs::service::AuthConfig cfg;

    auto signingKey = config.get<std::string>("auth.signing_key");
    if (signingKey.is_ok()) {
        cfg.signingKey = std::move(signingKey).value();
    }

    auto accessExpiry = config.get<int>("auth.access_token_expiry_seconds");
    if (accessExpiry.is_ok()) {
        cfg.accessTokenExpiry = std::chrono::seconds(accessExpiry.value());
    }

    auto refreshExpiry = config.get<int>("auth.refresh_token_expiry_seconds");
    if (refreshExpiry.is_ok()) {
        cfg.refreshTokenExpiry = std::chrono::seconds(refreshExpiry.value());
    }

    auto minPwLen = config.get<unsigned int>("auth.min_password_length");
    if (minPwLen.is_ok()) {
        cfg.minPasswordLength = minPwLen.value();
    }

    auto rateMax = config.get<unsigned int>("auth.rate_limit_max_attempts");
    if (rateMax.is_ok()) {
        cfg.rateLimitMaxAttempts = rateMax.value();
    }

    auto rateWindow = config.get<int>("auth.rate_limit_window_seconds");
    if (rateWindow.is_ok()) {
        cfg.rateLimitWindow = std::chrono::seconds(rateWindow.value());
    }

    auto jwtAlg = config.get<std::string>("auth.jwt_algorithm");
    if (jwtAlg.is_ok() && jwtAlg.value() == "RS256") {
        cfg.jwtAlgorithm = cgs::service::JwtAlgorithm::RS256;
    }

    auto rsaPrivateKey = config.get<std::string>("auth.rsa_private_key_pem");
    if (rsaPrivateKey.is_ok()) {
        cfg.rsaPrivateKeyPem = std::move(rsaPrivateKey).value();
    }

    auto rsaPublicKey = config.get<std::string>("auth.rsa_public_key_pem");
    if (rsaPublicKey.is_ok()) {
        cfg.rsaPublicKeyPem = std::move(rsaPublicKey).value();
    }

    auto blacklistInterval = config.get<int>("auth.blacklist_cleanup_interval_seconds");
    if (blacklistInterval.is_ok()) {
        cfg.blacklistCleanupInterval = std::chrono::seconds(blacklistInterval.value());
    }

    if (auto activeKid = config.get<std::string>("auth.active_key_id"); activeKid.is_ok()) {
        cfg.activeKeyId = std::move(activeKid).value();
    }

    constexpr std::string_view kVerifyKeyPrefix = "auth.verification_keys.";
    for (const auto& fullKey : config.keysWithPrefix(kVerifyKeyPrefix)) {
        const auto kid = std::string_view(fullKey).substr(kVerifyKeyPrefix.size());
        if (kid.empty()) {
            continue;
        }
        if (auto keyVal = config.get<std::string>(fullKey);
            keyVal.is_ok() && !keyVal.value().empty()) {
            cfg.verificationKeys.emplace(std::string(kid), std::move(keyVal).value());
        }
    }

    return cfg;
}

std::optional<cgs::foundation::DatabaseConfig> buildAuthDatabaseConfig(
    const cgs::foundation::ConfigManager& config) {
    auto connStr = config.get<std::string>("auth.database.connection_string");
    if (connStr.is_err() || connStr.value().empty()) {
        return std::nullopt;
    }

    cgs::foundation::DatabaseConfig dbCfg;
    dbCfg.connectionString = std::move(connStr).value();

    auto dbType = config.get<std::string>("auth.database.type");
    if (dbType.is_ok() && dbType.value() == "sqlite") {
        dbCfg.dbType = cgs::foundation::DatabaseType::SQLite;
    } else if (dbType.is_ok() && dbType.value() == "postgresql") {
        dbCfg.dbType = cgs::foundation::DatabaseType::PostgreSQL;
    } else if (dbCfg.connectionString == ":memory:" ||
               dbCfg.connectionString.find(".db") != std::string::npos ||
               dbCfg.connectionString.find(".sqlite") != std::string::npos) {
        dbCfg.dbType = cgs::foundation::DatabaseType::SQLite;
    }

    auto minConns = config.get<unsigned int>("auth.database.min_connections");
    if (minConns.is_ok()) {
        dbCfg.minConnections = minConns.value();
    }

    auto maxConns = config.get<unsigned int>("auth.database.max_connections");
    if (maxConns.is_ok()) {
        dbCfg.maxConnections = maxConns.value();
    }

    return dbCfg;
}

cgs::service::ServiceRpcServerConfig buildAuthRpcConfig(
    const cgs::foundation::ConfigManager& config) {
    cgs::service::ServiceRpcServerConfig rpc;
    rpc.serviceName = std::string(cgs::service::AuthGrpcServer::kServiceName);
    rpc.port = 9001;

    auto port = config.get<int>("auth.rpc.port");
    if (port.is_ok() && port.value() >= 0 && port.value() <= 65535) {
        rpc.port = static_cast<uint16_t>(port.value());
    }
    auto bindAddr = config.get<std::string>("auth.rpc.bind_address");
    if (bindAddr.is_ok() && !bindAddr.value().empty()) {
        rpc.bindAddress = std::move(bindAddr).value();
    }
    auto certPath = config.get<std::string>("auth.rpc.tls.cert_path");
    if (certPath.is_ok()) {
        rpc.tls.certPath = std::move(certPath).value();
    }
    auto keyPath = config.get<std::string>("auth.rpc.tls.key_path");
    if (keyPath.is_ok()) {
        rpc.tls.keyPath = std::move(keyPath).value();
    }
    auto caPath = config.get<std::string>("auth.rpc.tls.ca_path");
    if (caPath.is_ok()) {
        rpc.tls.caPath = std::move(caPath).value();
    }
    auto verifyPeer = config.get<bool>("auth.rpc.tls.verify_peer");
    if (verifyPeer.is_ok()) {
        rpc.tls.verifyPeer = verifyPeer.value();
    }
    auto autoGen = config.get<bool>("auth.rpc.tls.auto_generate_self_signed");
    if (autoGen.is_ok()) {
        rpc.tls.autoGenerateSelfSigned = autoGen.value();
    }
    return rpc;
}

cgs::service::AuthHttpConfig buildAuthHttpConfig(const cgs::foundation::ConfigManager& config) {
    cgs::service::AuthHttpConfig httpCfg;
    if (auto enabled = config.get<bool>("auth.http.enabled"); enabled.is_ok()) {
        httpCfg.enabled = enabled.value();
    }
    if (auto bindAddr = config.get<std::string>("auth.http.bind_address");
        bindAddr.is_ok() && !bindAddr.value().empty()) {
        httpCfg.bindAddress = std::move(bindAddr).value();
    }
    if (auto port = config.get<int>("auth.http.port");
        port.is_ok() && port.value() >= 0 && port.value() <= 65535) {
        httpCfg.port = static_cast<uint16_t>(port.value());
    }
    if (auto certPath = config.get<std::string>("auth.http.tls.cert_path");
        certPath.is_ok() && !certPath.value().empty()) {
        httpCfg.certPath = std::move(certPath).value();
        httpCfg.useTls = true;
    }
    if (auto keyPath = config.get<std::string>("auth.http.tls.key_path");
        keyPath.is_ok() && !keyPath.value().empty()) {
        httpCfg.keyPath = std::move(keyPath).value();
    }
    if (auto caPath = config.get<std::string>("auth.http.tls.ca_path");
        caPath.is_ok() && !caPath.value().empty()) {
        httpCfg.caPath = std::move(caPath).value();
    }
    return httpCfg;
}

}  // namespace

int main(int argc, char* argv[]) {
    cgs::service::ServiceBootstrap bootstrap;

    auto configPath = cgs::service::parseConfigArg(argc, argv);
    if (configPath.empty()) {
        configPath = "/etc/cgs/config.yaml";
    }

    cgs::foundation::ConfigManager config;
    auto loadResult = cgs::service::loadConfig(config, configPath);
    if (loadResult.is_err()) {
        std::cerr << "Failed to load config: " << loadResult.error().message << "\n";
        return EXIT_FAILURE;
    }

    auto& metrics = cgs::foundation::GameMetrics::instance();
    cgs::service::HealthServerConfig healthCfg;
    healthCfg.port = 9101;
    healthCfg.serviceName = "auth";
    cgs::service::HealthServer health(healthCfg, metrics);

    auto healthResult = health.start();
    if (healthResult.is_err()) {
        std::cerr << "Failed to start health server: " << healthResult.error().message << "\n";
        return EXIT_FAILURE;
    }

    auto authConfig = buildAuthConfig(config);

    std::shared_ptr<cgs::foundation::GameDatabase> authDb;
    std::shared_ptr<cgs::service::IUserRepository> userRepo;
    std::shared_ptr<cgs::service::ITokenStore> tokenStore;
    std::shared_ptr<cgs::service::ITokenBlacklist> tokenBlacklist;

    if (auto dbCfg = buildAuthDatabaseConfig(config); dbCfg.has_value()) {
        authDb = std::make_shared<cgs::foundation::GameDatabase>();
        auto connRes = authDb->connect(*dbCfg);
        if (connRes.is_err()) {
            std::cerr << "Failed to connect auth database: " << connRes.error().message << "\n";
            health.stop();
            return EXIT_FAILURE;
        }

        auto dbUsers = std::make_shared<cgs::service::DatabaseUserRepository>(authDb);
        auto userSchemaRes = dbUsers->initializeSchema();
        if (userSchemaRes.is_err()) {
            std::cerr << "Failed to initialize auth user schema: " << userSchemaRes.error().message
                      << "\n";
            authDb->disconnect();
            health.stop();
            return EXIT_FAILURE;
        }

        auto dbTokens = std::make_shared<cgs::service::DatabaseTokenStore>(authDb);
        auto tokenSchemaRes = dbTokens->initializeSchema();
        if (tokenSchemaRes.is_err()) {
            std::cerr << "Failed to initialize auth token schema: "
                      << tokenSchemaRes.error().message << "\n";
            authDb->disconnect();
            health.stop();
            return EXIT_FAILURE;
        }

        auto dbBlacklist = std::make_shared<cgs::service::DatabaseTokenBlacklist>(authDb);
        auto blSchemaRes = dbBlacklist->initializeSchema();
        if (blSchemaRes.is_err()) {
            std::cerr << "Failed to initialize auth blacklist schema: "
                      << blSchemaRes.error().message << "\n";
            authDb->disconnect();
            health.stop();
            return EXIT_FAILURE;
        }

        userRepo = std::move(dbUsers);
        tokenStore = std::move(dbTokens);
        tokenBlacklist = std::move(dbBlacklist);
    } else {
        userRepo = std::make_shared<cgs::service::InMemoryUserRepository>();
        tokenStore = std::make_shared<cgs::service::InMemoryTokenStore>();
    }

    auto authServer = std::make_shared<cgs::service::AuthServer>(
        authConfig, userRepo, tokenStore, tokenBlacklist);
    authServer->startCleanupScheduler();
    cgs::service::AuthGrpcServer grpcServer(authServer, buildAuthRpcConfig(config));

    auto rpcStart = grpcServer.start();
    if (rpcStart.is_err()) {
        std::cerr << "Failed to start auth gRPC server: " << rpcStart.error().message << "\n";
        authServer->stopCleanupScheduler();
        if (authDb) {
            authDb->disconnect();
        }
        health.stop();
        return EXIT_FAILURE;
    }

    std::unique_ptr<cgs::service::AuthHttpAdapter> httpAdapter;
    auto httpCfg = buildAuthHttpConfig(config);
    if (httpCfg.enabled) {
        httpAdapter = std::make_unique<cgs::service::AuthHttpAdapter>(authServer, httpCfg);
        auto httpStart = httpAdapter->start();
        if (httpStart.is_err()) {
            std::cerr << "Failed to start auth HTTP adapter: " << httpStart.error().message << "\n";
            grpcServer.stop();
            authServer->stopCleanupScheduler();
            if (authDb) {
                authDb->disconnect();
            }
            health.stop();
            return EXIT_FAILURE;
        }
    }

    (void)bootstrap.registerShutdownHook("health_stop",
                                         [&](std::chrono::milliseconds) { health.stop(); });
    if (authDb) {
        (void)bootstrap.registerShutdownHook(
            "auth_db_disconnect", [&](std::chrono::milliseconds) { authDb->disconnect(); });
    }
    (void)bootstrap.registerShutdownHook("auth_cleanup_stop", [&](std::chrono::milliseconds) {
        authServer->stopCleanupScheduler();
    });
    if (httpAdapter) {
        (void)bootstrap.registerShutdownHook(
            "auth_http_stop", [&](std::chrono::milliseconds) { httpAdapter->stop(); });
    }
    (void)bootstrap.registerShutdownHook("auth_grpc_stop",
                                         [&](std::chrono::milliseconds) { grpcServer.stop(); });
    (void)bootstrap.registerShutdownHook("health_unready", [&](std::chrono::milliseconds) {
        grpcServer.setServing(false);
        health.setReady(false);
    });

    auto onAuthConfigChange = [&metrics](std::string_view /*key*/) {
        metrics.incrementCounter("cgs_config_reloads_total", 1);
    };
    auto onKeyConfigChange = [&metrics, &config, authServer](std::string_view /*key*/) {
        authServer->rotateKeys(buildAuthConfig(config));
        metrics.incrementCounter("cgs_config_reloads_total", 1);
    };
    config.watch("auth.rate_limit_max_attempts", onAuthConfigChange);
    config.watch("auth.rate_limit_window_seconds", onAuthConfigChange);
    config.watch("auth.active_key_id", onKeyConfigChange);
    config.watch("auth.signing_key", onKeyConfigChange);
    config.watch("auth.jwt_algorithm", onKeyConfigChange);
    config.watch("auth.rsa_private_key_pem", onKeyConfigChange);
    config.watch("auth.rsa_public_key_pem", onKeyConfigChange);
    config.watch("auth.verification_keys.*", onKeyConfigChange);
    (void)cgs::service::enableLiveConfigWatch(config, bootstrap);

    health.setReady(true);

    std::cout << "Auth service started (config: " << configPath.string()
              << ", grpc_port: " << grpcServer.boundPort() << ", health_port: " << health.port()
              << ")\n";

    bootstrap.waitForShutdown();

    (void)bootstrap.shutdown();
    std::cout << "Auth service stopped\n";
    return EXIT_SUCCESS;
}
