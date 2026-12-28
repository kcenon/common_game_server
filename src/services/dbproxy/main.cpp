/// @file main.cpp
/// @brief DBProxy service entry point.
///
/// Standalone executable for the database proxy server.

#include "cgs/foundation/config_manager.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/dbproxy_server.hpp"
#include "cgs/service/dbproxy_types.hpp"
#include "cgs/service/health_server.hpp"
#include "cgs/service/service_runner.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

cgs::service::DBEndpointConfig buildEndpointConfig(const cgs::foundation::ConfigManager& config,
                                                   const std::string& prefix) {
    cgs::service::DBEndpointConfig ep;

    auto connStr = config.get<std::string>(prefix + ".connection_string");
    if (connStr.is_ok()) {
        ep.connectionString = std::move(connStr).value();
    }

    auto minConn = config.get<unsigned int>(prefix + ".min_connections");
    if (minConn.is_ok()) {
        ep.minConnections = minConn.value();
    }

    auto maxConn = config.get<unsigned int>(prefix + ".max_connections");
    if (maxConn.is_ok()) {
        ep.maxConnections = maxConn.value();
    }

    auto timeout = config.get<int>(prefix + ".connection_timeout_seconds");
    if (timeout.is_ok()) {
        ep.connectionTimeout = std::chrono::seconds(timeout.value());
    }

    return ep;
}

cgs::service::DBProxyConfig buildDBProxyConfig(const cgs::foundation::ConfigManager& config) {
    cgs::service::DBProxyConfig cfg;

    cfg.primary = buildEndpointConfig(config, "dbproxy.primary");

    for (unsigned int i = 0; i < 8; ++i) {
        auto prefix = "dbproxy.replicas." + std::to_string(i);
        auto connStr = config.get<std::string>(prefix + ".connection_string");
        if (connStr.is_ok()) {
            cfg.replicas.push_back(buildEndpointConfig(config, prefix));
        } else {
            break;
        }
    }

    auto cacheEnabled = config.get<bool>("dbproxy.cache.enabled");
    if (cacheEnabled.is_ok()) {
        cfg.cache.enabled = cacheEnabled.value();
    }

    auto maxEntries = config.get<unsigned int>("dbproxy.cache.max_entries");
    if (maxEntries.is_ok()) {
        cfg.cache.maxEntries = static_cast<std::size_t>(maxEntries.value());
    }

    auto ttl = config.get<int>("dbproxy.cache.default_ttl_seconds");
    if (ttl.is_ok()) {
        cfg.cache.defaultTtl = std::chrono::seconds(ttl.value());
    }

    auto healthCheck = config.get<int>("dbproxy.health_check_interval_seconds");
    if (healthCheck.is_ok()) {
        cfg.healthCheckInterval = std::chrono::seconds(healthCheck.value());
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
    cgs::service::HealthServer health({.port = 9103, .serviceName = "dbproxy"}, metrics);

    auto healthResult = health.start();
    if (healthResult.is_err()) {
        std::cerr << "Failed to start health server: " << healthResult.error().message << "\n";
        return EXIT_FAILURE;
    }

    auto dbCfg = buildDBProxyConfig(config);
    cgs::service::DBProxyServer server(dbCfg);

    auto startResult = server.start();
    if (startResult.is_err()) {
        std::cerr << "Failed to start dbproxy server: " << startResult.error().message << "\n";
        return EXIT_FAILURE;
    }

    (void)bootstrap.registerShutdownHook("health_stop",
                                         [&](std::chrono::milliseconds) { health.stop(); });
    (void)bootstrap.registerShutdownHook("dbproxy_stop",
                                         [&](std::chrono::milliseconds) { server.stop(); });
    (void)bootstrap.registerShutdownHook(
        "health_unready", [&](std::chrono::milliseconds) { health.setReady(false); });

    health.setReady(true);

    std::cout << "DBProxy server started (primary: " << dbCfg.primary.connectionString
              << ", replicas: " << dbCfg.replicas.size() << ", health_port: 9103)\n";

    bootstrap.waitForShutdown();

    std::cout << "Shutting down dbproxy server...\n";
    (void)bootstrap.shutdown();
    std::cout << "DBProxy server stopped\n";
    return EXIT_SUCCESS;
}
