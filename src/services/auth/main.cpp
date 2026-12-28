/// @file main.cpp
/// @brief Auth service entry point.
///
/// Standalone executable for the authentication service.

#include "cgs/foundation/config_manager.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/auth_server.hpp"
#include "cgs/service/auth_types.hpp"
#include "cgs/service/health_server.hpp"
#include "cgs/service/service_runner.hpp"
#include "cgs/service/token_store.hpp"
#include "cgs/service/user_repository.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>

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

    return cfg;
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
    cgs::service::HealthServer health({.port = 9101, .serviceName = "auth"}, metrics);

    auto healthResult = health.start();
    if (healthResult.is_err()) {
        std::cerr << "Failed to start health server: " << healthResult.error().message << "\n";
        return EXIT_FAILURE;
    }

    auto authConfig = buildAuthConfig(config);

    auto userRepo = std::make_shared<cgs::service::InMemoryUserRepository>();
    auto tokenStore = std::make_shared<cgs::service::InMemoryTokenStore>();

    cgs::service::AuthServer server(authConfig, userRepo, tokenStore);

    (void)bootstrap.registerShutdownHook("health_stop",
                                         [&](std::chrono::milliseconds) { health.stop(); });
    (void)bootstrap.registerShutdownHook(
        "health_unready", [&](std::chrono::milliseconds) { health.setReady(false); });

    health.setReady(true);

    std::cout << "Auth service started (config: " << configPath.string()
              << ", health_port: 9101)\n";

    bootstrap.waitForShutdown();

    (void)bootstrap.shutdown();
    std::cout << "Auth service stopped\n";
    return EXIT_SUCCESS;
}
