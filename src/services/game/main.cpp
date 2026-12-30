/// @file main.cpp
/// @brief Game service entry point.
///
/// Standalone executable for the game server exposing
/// cgs.game.v1.GameService over gRPC/HTTP2+TLS.

#include "cgs/foundation/config_manager.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/game_grpc.hpp"
#include "cgs/service/game_server.hpp"
#include "cgs/service/health_server.hpp"
#include "cgs/service/service_runner.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>

namespace {

cgs::service::GameServerConfig buildGameConfig(const cgs::foundation::ConfigManager& config) {
    cgs::service::GameServerConfig cfg;

    auto tickRate = config.get<unsigned int>("game.tick_rate");
    if (tickRate.is_ok()) {
        cfg.tickRate = tickRate.value();
    }

    auto maxInstances = config.get<unsigned int>("game.max_instances");
    if (maxInstances.is_ok()) {
        cfg.maxInstances = maxInstances.value();
    }

    auto cellSize = config.get<float>("game.spatial_cell_size");
    if (cellSize.is_ok()) {
        cfg.spatialCellSize = cellSize.value();
    }

    auto aiTick = config.get<float>("game.ai_tick_interval");
    if (aiTick.is_ok()) {
        cfg.aiTickInterval = aiTick.value();
    }

    auto parallelEcs = config.get<bool>("game.parallel_ecs");
    if (parallelEcs.is_ok()) {
        cfg.parallelEcs = parallelEcs.value();
    }

    auto ecsWorkers = config.get<unsigned int>("game.ecs_worker_threads");
    if (ecsWorkers.is_ok()) {
        cfg.ecsWorkerThreads = ecsWorkers.value();
    }

    return cfg;
}

cgs::service::ServiceRpcServerConfig buildGameRpcConfig(
    const cgs::foundation::ConfigManager& config) {
    cgs::service::ServiceRpcServerConfig rpc;
    rpc.serviceName = std::string(cgs::service::GameGrpcServer::kServiceName);
    rpc.port = 9010;

    auto port = config.get<int>("game.rpc.port");
    if (port.is_ok() && port.value() >= 0 && port.value() <= 65535) {
        rpc.port = static_cast<uint16_t>(port.value());
    }
    auto bindAddr = config.get<std::string>("game.rpc.bind_address");
    if (bindAddr.is_ok() && !bindAddr.value().empty()) {
        rpc.bindAddress = std::move(bindAddr).value();
    }
    auto certPath = config.get<std::string>("game.rpc.tls.cert_path");
    if (certPath.is_ok()) {
        rpc.tls.certPath = std::move(certPath).value();
    }
    auto keyPath = config.get<std::string>("game.rpc.tls.key_path");
    if (keyPath.is_ok()) {
        rpc.tls.keyPath = std::move(keyPath).value();
    }
    auto caPath = config.get<std::string>("game.rpc.tls.ca_path");
    if (caPath.is_ok()) {
        rpc.tls.caPath = std::move(caPath).value();
    }
    auto verifyPeer = config.get<bool>("game.rpc.tls.verify_peer");
    if (verifyPeer.is_ok()) {
        rpc.tls.verifyPeer = verifyPeer.value();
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
    healthCfg.port = 9110;
    healthCfg.serviceName = "game";
    cgs::service::HealthServer health(healthCfg, metrics);

    auto healthResult = health.start();
    if (healthResult.is_err()) {
        std::cerr << "Failed to start health server: " << healthResult.error().message << "\n";
        return EXIT_FAILURE;
    }

    auto gameCfg = buildGameConfig(config);
    auto server = std::make_shared<cgs::service::GameServer>(gameCfg);

    auto startResult = server->start();
    if (startResult.is_err()) {
        std::cerr << "Failed to start game server: " << startResult.error().message << "\n";
        health.stop();
        return EXIT_FAILURE;
    }

    cgs::service::GameGrpcServer grpcServer(server, buildGameRpcConfig(config));
    auto rpcStart = grpcServer.start();
    if (rpcStart.is_err()) {
        std::cerr << "Failed to start game gRPC server: " << rpcStart.error().message << "\n";
        server->stop();
        health.stop();
        return EXIT_FAILURE;
    }

    (void)bootstrap.registerShutdownHook("health_stop",
                                         [&](std::chrono::milliseconds) { health.stop(); });
    (void)bootstrap.registerShutdownHook("game_stop",
                                         [&](std::chrono::milliseconds) { server->stop(); });
    (void)bootstrap.registerShutdownHook("game_grpc_stop",
                                         [&](std::chrono::milliseconds) { grpcServer.stop(); });
    (void)bootstrap.registerShutdownHook("health_unready", [&](std::chrono::milliseconds) {
        grpcServer.setServing(false);
        health.setReady(false);
    });

    auto onGameConfigChange = [&metrics](std::string_view /*key*/) {
        metrics.incrementCounter("cgs_config_reloads_total", 1);
    };
    config.watch("game.ai_tick_interval", onGameConfigChange);
    config.watch("game.spatial_cell_size", onGameConfigChange);
    (void)cgs::service::enableLiveConfigWatch(config, bootstrap);

    health.setReady(true);

    std::cout << "Game server started (tick_rate: " << gameCfg.tickRate
              << " Hz, max_instances: " << gameCfg.maxInstances
              << ", grpc_port: " << grpcServer.boundPort() << ", health_port: " << health.port()
              << ")\n";

    bootstrap.waitForShutdown();

    std::cout << "Shutting down game server...\n";
    (void)bootstrap.shutdown();
    std::cout << "Game server stopped\n";
    return EXIT_SUCCESS;
}
