/// @file main.cpp
/// @brief Lobby service entry point.
///
/// Standalone executable for the lobby server exposing
/// cgs.lobby.v1.LobbyService over gRPC/HTTP2+TLS.

#include "cgs/foundation/config_manager.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/game_grpc.hpp"
#include "cgs/service/health_server.hpp"
#include "cgs/service/lobby_grpc.hpp"
#include "cgs/service/lobby_matchmaking_coordinator.hpp"
#include "cgs/service/lobby_server.hpp"
#include "cgs/service/lobby_types.hpp"
#include "cgs/service/service_runner.hpp"

#include <cctype>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

cgs::service::LobbyConfig buildLobbyConfig(const cgs::foundation::ConfigManager& config) {
    cgs::service::LobbyConfig cfg;

    auto minPlayers = config.get<unsigned int>("lobby.queue.min_players_per_match");
    if (minPlayers.is_ok()) {
        cfg.queueConfig.minPlayersPerMatch = minPlayers.value();
    }

    auto maxPlayers = config.get<unsigned int>("lobby.queue.max_players_per_match");
    if (maxPlayers.is_ok()) {
        cfg.queueConfig.maxPlayersPerMatch = maxPlayers.value();
    }

    auto initTol = config.get<int>("lobby.queue.initial_rating_tolerance");
    if (initTol.is_ok()) {
        cfg.queueConfig.initialRatingTolerance = initTol.value();
    }

    auto maxTol = config.get<int>("lobby.queue.max_rating_tolerance");
    if (maxTol.is_ok()) {
        cfg.queueConfig.maxRatingTolerance = maxTol.value();
    }

    auto expStep = config.get<int>("lobby.queue.expansion_step");
    if (expStep.is_ok()) {
        cfg.queueConfig.expansionStep = expStep.value();
    }

    auto expInterval = config.get<int>("lobby.queue.expansion_interval_seconds");
    if (expInterval.is_ok()) {
        cfg.queueConfig.expansionInterval = std::chrono::seconds(expInterval.value());
    }

    auto maxQueue = config.get<unsigned int>("lobby.queue.max_queue_size");
    if (maxQueue.is_ok()) {
        cfg.queueConfig.maxQueueSize = maxQueue.value();
    }

    auto maxParty = config.get<unsigned int>("lobby.max_party_size");
    if (maxParty.is_ok()) {
        cfg.maxPartySize = maxParty.value();
    }

    return cfg;
}

cgs::service::ServiceRpcServerConfig buildLobbyRpcConfig(
    const cgs::foundation::ConfigManager& config) {
    cgs::service::ServiceRpcServerConfig rpc;
    rpc.serviceName = std::string(cgs::service::LobbyGrpcServer::kServiceName);
    rpc.port = 9002;

    auto port = config.get<int>("lobby.rpc.port");
    if (port.is_ok() && port.value() >= 0 && port.value() <= 65535) {
        rpc.port = static_cast<uint16_t>(port.value());
    }
    auto bindAddr = config.get<std::string>("lobby.rpc.bind_address");
    if (bindAddr.is_ok() && !bindAddr.value().empty()) {
        rpc.bindAddress = std::move(bindAddr).value();
    }
    auto certPath = config.get<std::string>("lobby.rpc.tls.cert_path");
    if (certPath.is_ok()) {
        rpc.tls.certPath = std::move(certPath).value();
    }
    auto keyPath = config.get<std::string>("lobby.rpc.tls.key_path");
    if (keyPath.is_ok()) {
        rpc.tls.keyPath = std::move(keyPath).value();
    }
    auto caPath = config.get<std::string>("lobby.rpc.tls.ca_path");
    if (caPath.is_ok()) {
        rpc.tls.caPath = std::move(caPath).value();
    }
    auto verifyPeer = config.get<bool>("lobby.rpc.tls.verify_peer");
    if (verifyPeer.is_ok()) {
        rpc.tls.verifyPeer = verifyPeer.value();
    }
    auto autoGen = config.get<bool>("lobby.rpc.tls.auto_generate_self_signed");
    if (autoGen.is_ok()) {
        rpc.tls.autoGenerateSelfSigned = autoGen.value();
    }
    return rpc;
}

cgs::service::RpcTlsConfig buildLobbyClientTls(const cgs::foundation::ConfigManager& config) {
    cgs::service::RpcTlsConfig tls;
    if (auto caPath = config.get<std::string>("lobby.rpc.tls.ca_path"); caPath.is_ok()) {
        tls.caPath = std::move(caPath).value();
    }
    if (auto certPath = config.get<std::string>("lobby.rpc.tls.cert_path"); certPath.is_ok()) {
        tls.certPath = std::move(certPath).value();
    }
    if (auto keyPath = config.get<std::string>("lobby.rpc.tls.key_path"); keyPath.is_ok()) {
        tls.keyPath = std::move(keyPath).value();
    }
    if (auto srvName = config.get<std::string>("lobby.rpc.tls.server_name");
        srvName.is_ok() && !srvName.value().empty()) {
        tls.serverName = std::move(srvName).value();
    }
    if (auto verifyPeer = config.get<bool>("lobby.rpc.tls.verify_peer"); verifyPeer.is_ok()) {
        tls.verifyPeer = verifyPeer.value();
    }
    if (auto autoGen = config.get<bool>("lobby.rpc.tls.auto_generate_self_signed");
        autoGen.is_ok()) {
        tls.autoGenerateSelfSigned = autoGen.value();
    }
    return tls;
}

std::string trimAscii(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

std::vector<cgs::service::LobbyGameNode> buildGameNodeClients(
    const cgs::foundation::ConfigManager& config, const cgs::service::RpcTlsConfig& tls) {
    std::vector<cgs::service::LobbyGameNode> nodes;
    auto csvRes = config.get<std::string>("lobby.rpc.game_endpoints");
    if (csvRes.is_err() || csvRes.value().empty()) {
        return nodes;
    }
    std::stringstream ss(csvRes.value());
    std::string token;
    std::size_t idx = 0;
    while (std::getline(ss, token, ',')) {
        auto trimmed = trimAscii(token);
        if (trimmed.empty()) {
            continue;
        }
        std::string nodeId;
        std::string epRaw = trimmed;
        if (auto eq = trimmed.find('='); eq != std::string::npos) {
            nodeId = trimAscii(std::string_view(trimmed).substr(0, eq));
            epRaw = trimAscii(std::string_view(trimmed).substr(eq + 1));
        }
        if (auto ep = cgs::service::parseRpcEndpoint(epRaw); ep.has_value()) {
            if (nodeId.empty()) {
                nodeId = "game-" + std::to_string(idx);
            }
            cgs::service::ServiceRpcClientConfig cliCfg;
            cliCfg.clientId = "lobby-" + nodeId + "-client";
            cliCfg.endpoints = {*ep};
            cliCfg.tls = tls;
            auto client = std::make_shared<cgs::service::GameGrpcClient>(cliCfg);
            (void)client->connect();
            nodes.push_back(cgs::service::LobbyGameNode{std::move(nodeId), std::move(client)});
            ++idx;
        }
    }
    return nodes;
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
    healthCfg.port = 9102;
    healthCfg.serviceName = "lobby";
    cgs::service::HealthServer health(healthCfg, metrics);

    auto healthResult = health.start();
    if (healthResult.is_err()) {
        std::cerr << "Failed to start health server: " << healthResult.error().message << "\n";
        return EXIT_FAILURE;
    }

    auto lobbyCfg = buildLobbyConfig(config);
    auto server = std::make_shared<cgs::service::LobbyServer>(lobbyCfg);

    auto startResult = server->start();
    if (startResult.is_err()) {
        std::cerr << "Failed to start lobby server: " << startResult.error().message << "\n";
        health.stop();
        return EXIT_FAILURE;
    }

    cgs::service::LobbyGrpcServer grpcServer(server, buildLobbyRpcConfig(config));
    auto rpcStart = grpcServer.start();
    if (rpcStart.is_err()) {
        std::cerr << "Failed to start lobby gRPC server: " << rpcStart.error().message << "\n";
        server->stop();
        health.stop();
        return EXIT_FAILURE;
    }

    const auto clientTls = buildLobbyClientTls(config);
    auto gameNodes = buildGameNodeClients(config, clientTls);

    std::shared_ptr<cgs::service::GatewayPushClient> gatewayPush;
    if (auto gwEpRaw = config.get<std::string>("lobby.rpc.gateway_endpoint");
        gwEpRaw.is_ok() && !gwEpRaw.value().empty()) {
        if (auto ep = cgs::service::parseRpcEndpoint(gwEpRaw.value()); ep.has_value()) {
            cgs::service::ServiceRpcClientConfig gwCfg;
            gwCfg.clientId = "lobby-gateway-push-client";
            gwCfg.endpoints = {*ep};
            gwCfg.tls = clientTls;
            gatewayPush = std::make_shared<cgs::service::GatewayPushClient>(gwCfg);
            (void)gatewayPush->connect();
        }
    }

    cgs::service::LobbyMatchmakingConfig mmCfg;
    if (auto tickMs = config.get<int>("lobby.tick_interval_ms");
        tickMs.is_ok() && tickMs.value() > 0) {
        mmCfg.tickInterval = std::chrono::milliseconds(tickMs.value());
    }
    if (auto mapId = config.get<unsigned int>("lobby.default_map_id");
        mapId.is_ok() && mapId.value() > 0) {
        mmCfg.defaultMapId = mapId.value();
    }
    cgs::service::LobbyMatchmakingCoordinator matchmaking(
        server, mmCfg, &grpcServer, gatewayPush, gameNodes);
    matchmaking.start();

    (void)bootstrap.registerShutdownHook("health_stop",
                                         [&](std::chrono::milliseconds) { health.stop(); });
    (void)bootstrap.registerShutdownHook("lobby_clients_disconnect",
                                         [&](std::chrono::milliseconds) {
                                             if (gatewayPush) {
                                                 gatewayPush->disconnect();
                                             }
                                             for (const auto& node : gameNodes) {
                                                 if (node.client) {
                                                     node.client->disconnect();
                                                 }
                                             }
                                         });
    (void)bootstrap.registerShutdownHook("lobby_stop",
                                         [&](std::chrono::milliseconds) { server->stop(); });
    (void)bootstrap.registerShutdownHook("lobby_grpc_stop",
                                         [&](std::chrono::milliseconds) { grpcServer.stop(); });
    (void)bootstrap.registerShutdownHook("lobby_matchmaking_stop",
                                         [&](std::chrono::milliseconds) { matchmaking.stop(); });
    (void)bootstrap.registerShutdownHook("health_unready", [&](std::chrono::milliseconds) {
        grpcServer.setServing(false);
        health.setReady(false);
    });

    auto onLobbyConfigChange = [&metrics](std::string_view /*key*/) {
        metrics.incrementCounter("cgs_config_reloads_total", 1);
    };
    config.watch("lobby.queue.expansion_step", onLobbyConfigChange);
    config.watch("lobby.queue.max_rating_tolerance", onLobbyConfigChange);
    (void)cgs::service::enableLiveConfigWatch(config, bootstrap);

    health.setReady(true);

    std::cout << "Lobby server started (max_party: " << lobbyCfg.maxPartySize
              << ", max_queue: " << lobbyCfg.queueConfig.maxQueueSize
              << ", grpc_port: " << grpcServer.boundPort() << ", health_port: " << health.port()
              << ")\n";

    bootstrap.waitForShutdown();

    std::cout << "Shutting down lobby server...\n";
    (void)bootstrap.shutdown();
    std::cout << "Lobby server stopped\n";
    return EXIT_SUCCESS;
}
