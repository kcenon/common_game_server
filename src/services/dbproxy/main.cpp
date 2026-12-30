/// @file main.cpp
/// @brief DBProxy service entry point.
///
/// Standalone executable for the database proxy server exposing
/// cgs.dbproxy.v1.DBProxyService over gRPC/HTTP2+TLS.

#include "cgs/foundation/config_manager.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/dbproxy_grpc.hpp"
#include "cgs/service/dbproxy_server.hpp"
#include "cgs/service/dbproxy_types.hpp"
#include "cgs/service/health_server.hpp"
#include "cgs/service/service_runner.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>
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

    auto dbType = config.get<std::string>(prefix + ".type");
    if (dbType.is_ok() && dbType.value() == "sqlite") {
        ep.dbType = cgs::foundation::DatabaseType::SQLite;
    } else if (dbType.is_ok() && dbType.value() == "postgresql") {
        ep.dbType = cgs::foundation::DatabaseType::PostgreSQL;
    } else if (ep.connectionString == ":memory:" ||
               ep.connectionString.find(".db") != std::string::npos ||
               ep.connectionString.find(".sqlite") != std::string::npos) {
        ep.dbType = cgs::foundation::DatabaseType::SQLite;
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

cgs::service::ServiceRpcServerConfig buildDBProxyRpcConfig(
    const cgs::foundation::ConfigManager& config) {
    cgs::service::ServiceRpcServerConfig rpc;
    rpc.serviceName = std::string(cgs::service::DBProxyGrpcServer::kServiceName);
    rpc.port = 9003;

    auto port = config.get<int>("dbproxy.rpc.port");
    if (port.is_ok() && port.value() >= 0 && port.value() <= 65535) {
        rpc.port = static_cast<uint16_t>(port.value());
    }
    auto bindAddr = config.get<std::string>("dbproxy.rpc.bind_address");
    if (bindAddr.is_ok() && !bindAddr.value().empty()) {
        rpc.bindAddress = std::move(bindAddr).value();
    }
    auto certPath = config.get<std::string>("dbproxy.rpc.tls.cert_path");
    if (certPath.is_ok()) {
        rpc.tls.certPath = std::move(certPath).value();
    }
    auto keyPath = config.get<std::string>("dbproxy.rpc.tls.key_path");
    if (keyPath.is_ok()) {
        rpc.tls.keyPath = std::move(keyPath).value();
    }
    auto caPath = config.get<std::string>("dbproxy.rpc.tls.ca_path");
    if (caPath.is_ok()) {
        rpc.tls.caPath = std::move(caPath).value();
    }
    auto verifyPeer = config.get<bool>("dbproxy.rpc.tls.verify_peer");
    if (verifyPeer.is_ok()) {
        rpc.tls.verifyPeer = verifyPeer.value();
    }
    auto autoGen = config.get<bool>("dbproxy.rpc.tls.auto_generate_self_signed");
    if (autoGen.is_ok()) {
        rpc.tls.autoGenerateSelfSigned = autoGen.value();
    }
    return rpc;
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
    healthCfg.port = 9103;
    healthCfg.serviceName = "dbproxy";
    cgs::service::HealthServer health(healthCfg, metrics);

    auto healthResult = health.start();
    if (healthResult.is_err()) {
        std::cerr << "Failed to start health server: " << healthResult.error().message << "\n";
        return EXIT_FAILURE;
    }

    auto dbCfg = buildDBProxyConfig(config);
    auto server = std::make_shared<cgs::service::DBProxyServer>(dbCfg);

    auto startResult = server->start();
    if (startResult.is_err()) {
        std::cerr << "Failed to start dbproxy server: " << startResult.error().message << "\n";
        health.stop();
        return EXIT_FAILURE;
    }

    cgs::service::DBProxyGrpcServer grpcServer(server, buildDBProxyRpcConfig(config));
    auto rpcStart = grpcServer.start();
    if (rpcStart.is_err()) {
        std::cerr << "Failed to start dbproxy gRPC server: " << rpcStart.error().message << "\n";
        server->stop();
        health.stop();
        return EXIT_FAILURE;
    }

    (void)bootstrap.registerShutdownHook("health_stop",
                                         [&](std::chrono::milliseconds) { health.stop(); });
    (void)bootstrap.registerShutdownHook("dbproxy_stop",
                                         [&](std::chrono::milliseconds) { server->stop(); });
    (void)bootstrap.registerShutdownHook("dbproxy_grpc_stop",
                                         [&](std::chrono::milliseconds) { grpcServer.stop(); });
    (void)bootstrap.registerShutdownHook("health_unready", [&](std::chrono::milliseconds) {
        grpcServer.setServing(false);
        health.setReady(false);
    });

    auto onDbProxyConfigChange = [&metrics](std::string_view /*key*/) {
        metrics.incrementCounter("cgs_config_reloads_total", 1);
    };
    config.watch("dbproxy.cache.default_ttl_seconds", onDbProxyConfigChange);
    config.watch("dbproxy.health_check_interval_seconds", onDbProxyConfigChange);
    (void)cgs::service::enableLiveConfigWatch(config, bootstrap);

    health.setReady(true);

    std::cout << "DBProxy server started (primary: " << dbCfg.primary.connectionString
              << ", replicas: " << dbCfg.replicas.size()
              << ", grpc_port: " << grpcServer.boundPort() << ", health_port: " << health.port()
              << ")\n";

    bootstrap.waitForShutdown();

    std::cout << "Shutting down dbproxy server...\n";
    (void)bootstrap.shutdown();
    std::cout << "DBProxy server stopped\n";
    return EXIT_SUCCESS;
}
