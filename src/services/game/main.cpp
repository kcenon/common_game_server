/// @file main.cpp
/// @brief Game service entry point.
///
/// Standalone executable for the game server exposing
/// cgs.game.v1.GameService over gRPC/HTTP2+TLS.

#include "cgs/foundation/config_manager.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/plugin/mmorpg_plugin.hpp"
#include "cgs/plugin/plugin_manager.hpp"
#include "cgs/service/dbproxy_grpc.hpp"
#include "cgs/service/game_grpc.hpp"
#include "cgs/service/game_server.hpp"
#include "cgs/service/health_server.hpp"
#include "cgs/service/persistence_manager.hpp"
#include "cgs/service/service_runner.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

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
    auto autoGen = config.get<bool>("game.rpc.tls.auto_generate_self_signed");
    if (autoGen.is_ok()) {
        rpc.tls.autoGenerateSelfSigned = autoGen.value();
    }
    return rpc;
}

cgs::service::PersistenceConfig buildPersistenceConfig(
    const cgs::foundation::ConfigManager& config) {
    cgs::service::PersistenceConfig cfg;
    const auto defaultRoot = std::filesystem::temp_directory_path() / "cgs";
    cfg.wal.directory = defaultRoot / "wal";
    cfg.snapshot.directory = defaultRoot / "snapshots";

    if (auto walDir = config.get<std::string>("game.persistence.wal_dir");
        walDir.is_ok() && !walDir.value().empty()) {
        cfg.wal.directory = std::move(walDir).value();
    }
    if (auto snapDir = config.get<std::string>("game.persistence.snapshot_dir");
        snapDir.is_ok() && !snapDir.value().empty()) {
        cfg.snapshot.directory = std::move(snapDir).value();
    }
    if (auto interval = config.get<int>("game.persistence.snapshot_interval_seconds");
        interval.is_ok() && interval.value() > 0) {
        cfg.snapshotInterval = std::chrono::seconds(interval.value());
    }
    if (auto maxRetained = config.get<unsigned int>("game.persistence.max_snapshots");
        maxRetained.is_ok() && maxRetained.value() > 0) {
        cfg.snapshot.maxRetained = maxRetained.value();
    }
    if (auto sync = config.get<bool>("game.persistence.sync_on_write"); sync.is_ok()) {
        cfg.wal.syncOnWrite = sync.value();
    }
    return cfg;
}

std::vector<uint32_t> parseBootstrapMaps(const cgs::foundation::ConfigManager& config) {
    std::vector<uint32_t> maps;
    if (auto raw = config.get<std::string>("game.bootstrap_maps");
        raw.is_ok() && !raw.value().empty()) {
        std::stringstream ss(raw.value());
        std::string token;
        while (std::getline(ss, token, ',')) {
            try {
                const auto parsed = std::stoul(token);
                if (parsed > 0) {
                    maps.push_back(static_cast<uint32_t>(parsed));
                }
            } catch (...) {}
        }
    }
    if (maps.empty()) {
        maps.push_back(1);
    }
    return maps;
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

    std::shared_ptr<cgs::service::DBProxyGrpcClient> dbProxyClient;
    if (auto dbEpRaw = config.get<std::string>("game.rpc.dbproxy_endpoint");
        dbEpRaw.is_ok() && !dbEpRaw.value().empty()) {
        if (auto ep = cgs::service::parseRpcEndpoint(dbEpRaw.value()); ep.has_value()) {
            cgs::service::ServiceRpcClientConfig dbCliCfg;
            dbCliCfg.clientId = "game-dbproxy-client";
            dbCliCfg.endpoints = {*ep};
            if (auto caPath = config.get<std::string>("game.rpc.tls.ca_path"); caPath.is_ok()) {
                dbCliCfg.tls.caPath = std::move(caPath).value();
            }
            if (auto certPath = config.get<std::string>("game.rpc.tls.cert_path");
                certPath.is_ok()) {
                dbCliCfg.tls.certPath = std::move(certPath).value();
            }
            if (auto keyPath = config.get<std::string>("game.rpc.tls.key_path"); keyPath.is_ok()) {
                dbCliCfg.tls.keyPath = std::move(keyPath).value();
            }
            if (auto srvName = config.get<std::string>("game.rpc.tls.server_name");
                srvName.is_ok() && !srvName.value().empty()) {
                dbCliCfg.tls.serverName = std::move(srvName).value();
            }
            if (auto verifyPeer = config.get<bool>("game.rpc.tls.verify_peer");
                verifyPeer.is_ok()) {
                dbCliCfg.tls.verifyPeer = verifyPeer.value();
            }
            if (auto autoGen = config.get<bool>("game.rpc.tls.auto_generate_self_signed");
                autoGen.is_ok()) {
                dbCliCfg.tls.autoGenerateSelfSigned = autoGen.value();
            }
            dbProxyClient = std::make_shared<cgs::service::DBProxyGrpcClient>(dbCliCfg);
            (void)dbProxyClient->connect();
        }
    }

    cgs::plugin::PluginManager pluginManager;
    cgs::plugin::PluginContext pluginCtx;
    pluginCtx.services = &bootstrap.services();
    pluginCtx.eventBus = &pluginManager.GetEventBus();
    pluginManager.SetContext(pluginCtx);
    (void)pluginManager.RegisterStaticPlugins();
    if (auto pluginsRaw = config.get<std::string>("game.plugins");
        pluginsRaw.is_ok() && !pluginsRaw.value().empty()) {
        std::stringstream ss(pluginsRaw.value());
        std::string pathStr;
        while (std::getline(ss, pathStr, ',')) {
            if (!pathStr.empty()) {
                (void)pluginManager.LoadPlugin(pathStr);
            }
        }
    }
    (void)pluginManager.InitializeAll();
    (void)pluginManager.ActivateAll();

    cgs::plugin::MMORPGPlugin mmorpgPlugin;
    (void)mmorpgPlugin.OnLoad(pluginCtx);
    (void)mmorpgPlugin.OnInit();

    bool persistenceEnabled = true;
    if (auto pEnabled = config.get<bool>("game.persistence.enabled"); pEnabled.is_ok()) {
        persistenceEnabled = pEnabled.value();
    }
    std::unique_ptr<cgs::service::PersistenceManager> persistence;
    if (persistenceEnabled) {
        persistence =
            std::make_unique<cgs::service::PersistenceManager>(buildPersistenceConfig(config));
        auto attachRes = cgs::service::attachGamePersistence(*server, *persistence, dbProxyClient);
        if (attachRes.is_err()) {
            std::cerr << "Failed to initialize game persistence: " << attachRes.error().message
                      << "\n";
            mmorpgPlugin.OnShutdown();
            mmorpgPlugin.OnUnload();
            pluginManager.ShutdownAll();
            pluginManager.UnloadAll();
            if (dbProxyClient) {
                dbProxyClient->disconnect();
            }
            health.stop();
            return EXIT_FAILURE;
        }
    }

    for (uint32_t mapId : parseBootstrapMaps(config)) {
        if (server->availableInstances(mapId).empty()) {
            (void)server->createInstance(mapId, 100);
        }
    }

    auto startResult = server->start();
    if (startResult.is_err()) {
        std::cerr << "Failed to start game server: " << startResult.error().message << "\n";
        if (persistence) {
            persistence->stop();
        }
        mmorpgPlugin.OnShutdown();
        mmorpgPlugin.OnUnload();
        pluginManager.ShutdownAll();
        pluginManager.UnloadAll();
        if (dbProxyClient) {
            dbProxyClient->disconnect();
        }
        health.stop();
        return EXIT_FAILURE;
    }

    cgs::service::GameGrpcServer grpcServer(server, buildGameRpcConfig(config));
    grpcServer.enableAoiDeltaPush(true);
    auto rpcStart = grpcServer.start();
    if (rpcStart.is_err()) {
        std::cerr << "Failed to start game gRPC server: " << rpcStart.error().message << "\n";
        grpcServer.enableAoiDeltaPush(false);
        if (persistence) {
            persistence->stop();
        }
        server->stop();
        mmorpgPlugin.OnShutdown();
        mmorpgPlugin.OnUnload();
        pluginManager.ShutdownAll();
        pluginManager.UnloadAll();
        if (dbProxyClient) {
            dbProxyClient->disconnect();
        }
        health.stop();
        return EXIT_FAILURE;
    }

    (void)bootstrap.registerShutdownHook("health_stop",
                                         [&](std::chrono::milliseconds) { health.stop(); });
    if (dbProxyClient) {
        (void)bootstrap.registerShutdownHook(
            "dbproxy_disconnect", [&](std::chrono::milliseconds) { dbProxyClient->disconnect(); });
    }
    (void)bootstrap.registerShutdownHook("plugin_shutdown", [&](std::chrono::milliseconds) {
        mmorpgPlugin.OnShutdown();
        mmorpgPlugin.OnUnload();
        pluginManager.ShutdownAll();
        pluginManager.UnloadAll();
    });
    (void)bootstrap.registerShutdownHook("game_stop",
                                         [&](std::chrono::milliseconds) { server->stop(); });
    if (persistence) {
        (void)bootstrap.registerShutdownHook(
            "persistence_stop", [&](std::chrono::milliseconds) { persistence->stop(); });
    }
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
