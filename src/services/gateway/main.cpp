/// @file main.cpp
/// @brief Gateway service entry point.
///
/// Standalone executable for the gateway server: accepts client connections
/// via GameNetworkManager (TCP, WebSocket, optional QUIC/DTLS) and delegates
/// authentication and message forwarding to remote Auth, Lobby, and Game
/// microservices over gRPC/HTTP2+TLS.

#include "cgs/foundation/config_manager.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/auth_grpc.hpp"
#include "cgs/service/game_grpc.hpp"
#include "cgs/service/gateway_network_runtime.hpp"
#include "cgs/service/gateway_server.hpp"
#include "cgs/service/gateway_types.hpp"
#include "cgs/service/health_server.hpp"
#include "cgs/service/lobby_grpc.hpp"
#include "cgs/service/service_rpc.hpp"
#include "cgs/service/service_runner.hpp"

#include <cctype>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct NamedGameEndpoint {
    std::string nodeId;
    cgs::service::RpcEndpoint endpoint;
};

std::string trimWhitespace(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

std::vector<cgs::service::RpcEndpoint> parseEndpointList(const std::string& csv,
                                                         const std::string& fallback) {
    std::vector<cgs::service::RpcEndpoint> out;
    std::stringstream ss(csv.empty() ? fallback : csv);
    std::string token;
    while (std::getline(ss, token, ',')) {
        if (auto ep = cgs::service::parseRpcEndpoint(token); ep.has_value()) {
            out.push_back(std::move(*ep));
        }
    }
    if (out.empty()) {
        if (auto ep = cgs::service::parseRpcEndpoint(fallback); ep.has_value()) {
            out.push_back(std::move(*ep));
        }
    }
    return out;
}

std::vector<NamedGameEndpoint> parseNamedGameEndpoints(const std::string& csv,
                                                       const std::string& fallback) {
    std::vector<NamedGameEndpoint> out;
    std::stringstream ss(csv.empty() ? fallback : csv);
    std::string token;
    std::size_t idx = 0;
    while (std::getline(ss, token, ',')) {
        auto trimmed = trimWhitespace(token);
        if (trimmed.empty()) {
            continue;
        }
        std::string nodeId;
        std::string epRaw = trimmed;
        if (auto eq = trimmed.find('='); eq != std::string::npos) {
            nodeId = trimWhitespace(std::string_view(trimmed).substr(0, eq));
            epRaw = trimWhitespace(std::string_view(trimmed).substr(eq + 1));
        }
        if (auto ep = cgs::service::parseRpcEndpoint(epRaw); ep.has_value()) {
            if (nodeId.empty()) {
                nodeId = "game-" + std::to_string(idx);
            }
            out.push_back(NamedGameEndpoint{std::move(nodeId), std::move(*ep)});
            ++idx;
        }
    }
    if (out.empty()) {
        if (auto ep = cgs::service::parseRpcEndpoint(fallback); ep.has_value()) {
            out.push_back(NamedGameEndpoint{"game-0", std::move(*ep)});
        }
    }
    return out;
}

cgs::service::RpcTlsConfig buildRpcClientTls(const cgs::foundation::ConfigManager& config) {
    cgs::service::RpcTlsConfig tls;
    auto caPath = config.get<std::string>("gateway.rpc.tls.ca_path");
    if (caPath.is_ok()) {
        tls.caPath = std::move(caPath).value();
    }
    auto certPath = config.get<std::string>("gateway.rpc.tls.cert_path");
    if (certPath.is_ok()) {
        tls.certPath = std::move(certPath).value();
    }
    auto keyPath = config.get<std::string>("gateway.rpc.tls.key_path");
    if (keyPath.is_ok()) {
        tls.keyPath = std::move(keyPath).value();
    }
    auto serverName = config.get<std::string>("gateway.rpc.tls.server_name");
    if (serverName.is_ok() && !serverName.value().empty()) {
        tls.serverName = std::move(serverName).value();
    }
    auto verifyPeer = config.get<bool>("gateway.rpc.tls.verify_peer");
    if (verifyPeer.is_ok()) {
        tls.verifyPeer = verifyPeer.value();
    }
    auto autoGen = config.get<bool>("gateway.rpc.tls.auto_generate_self_signed");
    if (autoGen.is_ok()) {
        tls.autoGenerateSelfSigned = autoGen.value();
    }
    return tls;
}

cgs::service::GatewayConfig buildGatewayConfig(const cgs::foundation::ConfigManager& config) {
    cgs::service::GatewayConfig cfg;

    auto tcpPort = config.get<int>("gateway.tcp_port");
    if (tcpPort.is_ok()) {
        cfg.tcpPort = static_cast<uint16_t>(tcpPort.value());
    }

    auto wsPort = config.get<int>("gateway.websocket_port");
    if (wsPort.is_ok()) {
        cfg.webSocketPort = static_cast<uint16_t>(wsPort.value());
    }

    auto authTimeout = config.get<int>("gateway.auth_timeout_seconds");
    if (authTimeout.is_ok()) {
        cfg.authTimeout = std::chrono::seconds(authTimeout.value());
    }

    auto rlCapacity = config.get<unsigned int>("gateway.rate_limit_capacity");
    if (rlCapacity.is_ok()) {
        cfg.rateLimitCapacity = rlCapacity.value();
    }

    auto rlRefill = config.get<unsigned int>("gateway.rate_limit_refill_rate");
    if (rlRefill.is_ok()) {
        cfg.rateLimitRefillRate = rlRefill.value();
    }

    auto maxConn = config.get<unsigned int>("gateway.max_connections");
    if (maxConn.is_ok()) {
        cfg.maxConnections = maxConn.value();
    }

    auto idleTimeout = config.get<int>("gateway.idle_timeout_seconds");
    if (idleTimeout.is_ok()) {
        cfg.idleTimeout = std::chrono::seconds(idleTimeout.value());
    }

    return cfg;
}

cgs::service::GatewayNetworkConfig buildNetworkConfig(const cgs::foundation::ConfigManager& config,
                                                      const cgs::service::GatewayConfig& gwCfg) {
    cgs::service::GatewayNetworkConfig net;
    net.enableTcp = gwCfg.tcpPort > 0;
    net.tcpPort = gwCfg.tcpPort;
    net.enableWebSocket = gwCfg.webSocketPort > 0;
    net.webSocketPort = gwCfg.webSocketPort;

    auto quicPort = config.get<int>("gateway.quic_port");
    if (quicPort.is_ok() && quicPort.value() > 0 && quicPort.value() <= 65535) {
        net.enableQuic = true;
        net.quicPort = static_cast<uint16_t>(quicPort.value());
    }

    auto dtlsPort = config.get<int>("gateway.dtls_port");
    if (dtlsPort.is_ok() && dtlsPort.value() > 0 && dtlsPort.value() <= 65535) {
        net.enableDtls = true;
        net.dtlsPort = static_cast<uint16_t>(dtlsPort.value());
    }

    auto certPath = config.get<std::string>("gateway.tls.cert_path");
    if (certPath.is_ok()) {
        net.tls.certPath = std::move(certPath).value();
    }
    auto keyPath = config.get<std::string>("gateway.tls.key_path");
    if (keyPath.is_ok()) {
        net.tls.keyPath = std::move(keyPath).value();
    }
    auto caPath = config.get<std::string>("gateway.tls.ca_path");
    if (caPath.is_ok()) {
        net.tls.caPath = std::move(caPath).value();
    }

    auto maxPending = config.get<unsigned int>("gateway.max_pending_outbound_messages");
    if (maxPending.is_ok()) {
        net.maxPendingOutboundMessages = static_cast<std::size_t>(maxPending.value());
    }

    if (auto maintMs = config.get<int>("gateway.maintenance_interval_ms");
        maintMs.is_ok() && maintMs.value() > 0) {
        net.maintenanceInterval = std::chrono::milliseconds(maintMs.value());
    }
    if (auto hbSec = config.get<int>("gateway.heartbeat_interval_seconds");
        hbSec.is_ok() && hbSec.value() > 0) {
        net.heartbeatInterval = std::chrono::seconds(hbSec.value());
    }
    if (auto pushPort = config.get<int>("gateway.push_rpc.port");
        pushPort.is_ok() && pushPort.value() > 0 && pushPort.value() <= 65535) {
        net.enablePushServer = true;
        net.pushPort = static_cast<uint16_t>(pushPort.value());
        if (auto bindAddr = config.get<std::string>("gateway.push_rpc.bind_address");
            bindAddr.is_ok() && !bindAddr.value().empty()) {
            net.pushBindAddress = std::move(bindAddr).value();
        }
        net.pushRpcTls = buildRpcClientTls(config);
        if (auto pCa = config.get<std::string>("gateway.push_rpc.tls.ca_path"); pCa.is_ok()) {
            net.pushRpcTls.caPath = std::move(pCa).value();
        }
        if (auto pCert = config.get<std::string>("gateway.push_rpc.tls.cert_path"); pCert.is_ok()) {
            net.pushRpcTls.certPath = std::move(pCert).value();
        }
        if (auto pKey = config.get<std::string>("gateway.push_rpc.tls.key_path"); pKey.is_ok()) {
            net.pushRpcTls.keyPath = std::move(pKey).value();
        }
        if (auto pVerify = config.get<bool>("gateway.push_rpc.tls.verify_peer"); pVerify.is_ok()) {
            net.pushRpcTls.verifyPeer = pVerify.value();
        }
        if (auto pAutoGen = config.get<bool>("gateway.push_rpc.tls.auto_generate_self_signed");
            pAutoGen.is_ok()) {
            net.pushRpcTls.autoGenerateSelfSigned = pAutoGen.value();
        }
    }

    return net;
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
    healthCfg.port = 9100;
    healthCfg.serviceName = "gateway";
    cgs::service::HealthServer health(healthCfg, metrics);

    auto healthResult = health.start();
    if (healthResult.is_err()) {
        std::cerr << "Failed to start health server: " << healthResult.error().message << "\n";
        return EXIT_FAILURE;
    }

    const auto rpcTls = buildRpcClientTls(config);

    auto authEpStr = config.get<std::string>("gateway.rpc.auth_endpoint");
    cgs::service::ServiceRpcClientConfig authRpcCfg;
    authRpcCfg.clientId = "gateway-auth-client";
    authRpcCfg.endpoints =
        parseEndpointList(authEpStr.is_ok() ? authEpStr.value() : "", "127.0.0.1:9001");
    authRpcCfg.tls = rpcTls;
    auto authClient = std::make_shared<cgs::service::AuthGrpcClient>(authRpcCfg);

    auto lobbyEpStr = config.get<std::string>("gateway.rpc.lobby_endpoint");
    cgs::service::ServiceRpcClientConfig lobbyRpcCfg;
    lobbyRpcCfg.clientId = "gateway-lobby-client";
    lobbyRpcCfg.endpoints =
        parseEndpointList(lobbyEpStr.is_ok() ? lobbyEpStr.value() : "", "127.0.0.1:9002");
    lobbyRpcCfg.tls = rpcTls;
    auto lobbyClient = std::make_shared<cgs::service::LobbyGrpcClient>(lobbyRpcCfg);

    auto gameEpsStr = config.get<std::string>("gateway.rpc.game_endpoints");
    const auto namedGameEps =
        parseNamedGameEndpoints(gameEpsStr.is_ok() ? gameEpsStr.value() : "", "127.0.0.1:9010");
    std::vector<std::pair<std::string, std::shared_ptr<cgs::service::GameGrpcClient>>> gameNodes;
    gameNodes.reserve(namedGameEps.size());
    for (const auto& entry : namedGameEps) {
        cgs::service::ServiceRpcClientConfig nodeRpcCfg;
        nodeRpcCfg.clientId = "gateway-" + entry.nodeId + "-client";
        nodeRpcCfg.endpoints = {entry.endpoint};
        nodeRpcCfg.tls = rpcTls;
        auto nodeClient = std::make_shared<cgs::service::GameGrpcClient>(nodeRpcCfg);
        (void)nodeClient->connect();
        gameNodes.emplace_back(entry.nodeId, std::move(nodeClient));
    }

    // Best-effort initial connect; autoReconnect handles lazy connection if
    // downstream pods finish starting after the gateway.
    (void)authClient->connect();
    (void)lobbyClient->connect();

    auto gwConfig = buildGatewayConfig(config);
    auto gateway = std::make_shared<cgs::service::GatewayServer>(gwConfig, authClient);
    gateway->addRoute(0x0100, 0x01FF, "game", true);
    gateway->addRoute(0x0200, 0x02FF, "lobby", true);

    auto startResult = gateway->start();
    if (startResult.is_err()) {
        std::cerr << "Failed to start gateway: " << startResult.error().message << "\n";
        health.stop();
        return EXIT_FAILURE;
    }

    auto netCfg = buildNetworkConfig(config, gwConfig);
    std::optional<cgs::service::EphemeralTlsCerts> ephemeralTls;
    if ((netCfg.enableQuic || netCfg.enableDtls) && !netCfg.tls.isValid()) {
        auto certsRes = cgs::service::generateSelfSignedTlsCerts("gateway");
        if (certsRes.is_ok()) {
            ephemeralTls.emplace(std::move(certsRes).value());
            netCfg.tls.certPath = ephemeralTls->certPath;
            netCfg.tls.keyPath = ephemeralTls->keyPath;
        }
    }

    cgs::service::GatewayNetworkRuntime runtime(gateway, netCfg, nullptr, lobbyClient);
    for (const auto& [nodeId, nodeClient] : gameNodes) {
        runtime.registerGameNode(nodeId, nodeClient);
    }
    auto runtimeRes = runtime.start();
    if (runtimeRes.is_err()) {
        std::cerr << "Failed to start gateway network runtime: " << runtimeRes.error().message
                  << "\n";
        gateway->stop();
        health.stop();
        return EXIT_FAILURE;
    }

    // Hooks execute in LIFO order: unready -> runtime -> gateway -> rpc clients -> health.
    (void)bootstrap.registerShutdownHook("health_stop",
                                         [&](std::chrono::milliseconds) { health.stop(); });
    (void)bootstrap.registerShutdownHook("rpc_clients_disconnect", [&](std::chrono::milliseconds) {
        for (const auto& [nodeId, nodeClient] : gameNodes) {
            (void)nodeId;
            if (nodeClient) {
                nodeClient->disconnect();
            }
        }
        lobbyClient->disconnect();
        authClient->disconnect();
    });
    (void)bootstrap.registerShutdownHook("gateway_stop",
                                         [&](std::chrono::milliseconds) { gateway->stop(); });
    (void)bootstrap.registerShutdownHook("gateway_net_stop",
                                         [&](std::chrono::milliseconds) { runtime.stop(); });
    (void)bootstrap.registerShutdownHook(
        "health_unready", [&](std::chrono::milliseconds) { health.setReady(false); });

    auto onGatewayConfigChange = [&metrics](std::string_view /*key*/) {
        metrics.incrementCounter("cgs_config_reloads_total", 1);
    };
    config.watch("gateway.idle_timeout_seconds", onGatewayConfigChange);
    config.watch("gateway.rate_limit_refill_rate", onGatewayConfigChange);
    (void)cgs::service::enableLiveConfigWatch(config, bootstrap);

    health.setReady(true);

    std::cout << "Gateway server started (tcp:" << gwConfig.tcpPort
              << " ws:" << gwConfig.webSocketPort << ", health_port: " << health.port() << ")\n";

    bootstrap.waitForShutdown();

    std::cout << "Shutting down gateway...\n";
    (void)bootstrap.shutdown();
    std::cout << "Gateway server stopped\n";
    return EXIT_SUCCESS;
}
