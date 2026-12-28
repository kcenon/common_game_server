/// @file main.cpp
/// @brief Game service entry point.
///
/// Standalone executable for the game server.

#include "cgs/foundation/config_manager.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/game_server.hpp"
#include "cgs/service/health_server.hpp"
#include "cgs/service/service_runner.hpp"

#include <cstdlib>
#include <iostream>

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
    cgs::service::HealthServer health({.port = 9110, .serviceName = "game"}, metrics);

    auto healthResult = health.start();
    if (healthResult.is_err()) {
        std::cerr << "Failed to start health server: " << healthResult.error().message << "\n";
        return EXIT_FAILURE;
    }

    auto gameCfg = buildGameConfig(config);
    cgs::service::GameServer server(gameCfg);

    auto startResult = server.start();
    if (startResult.is_err()) {
        std::cerr << "Failed to start game server: " << startResult.error().message << "\n";
        return EXIT_FAILURE;
    }

    (void)bootstrap.registerShutdownHook("health_stop",
                                         [&](std::chrono::milliseconds) { health.stop(); });
    (void)bootstrap.registerShutdownHook("game_stop",
                                         [&](std::chrono::milliseconds) { server.stop(); });
    (void)bootstrap.registerShutdownHook(
        "health_unready", [&](std::chrono::milliseconds) { health.setReady(false); });

    health.setReady(true);

    std::cout << "Game server started (tick_rate: " << gameCfg.tickRate
              << " Hz, max_instances: " << gameCfg.maxInstances << ", health_port: 9110)\n";

    bootstrap.waitForShutdown();

    std::cout << "Shutting down game server...\n";
    (void)bootstrap.shutdown();
    std::cout << "Game server stopped\n";
    return EXIT_SUCCESS;
}
