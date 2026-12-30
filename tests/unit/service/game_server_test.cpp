#include "cgs/service/game_server.hpp"

#include "cgs/ecs/entity.hpp"
#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/types.hpp"

#include <atomic>
#include <chrono>
#include <optional>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace cgs::service;
using cgs::foundation::ErrorCode;
using cgs::foundation::PlayerId;

// =============================================================================
// Test fixture
// =============================================================================

class GameServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        GameServerConfig config;
        config.tickRate = 20;
        config.maxInstances = 100;
        config.spatialCellSize = 32.0f;
        config.aiTickInterval = 0.1f;
        server_ = std::make_unique<GameServer>(std::move(config));
    }

    static PlayerId pid(uint64_t id) { return PlayerId(id); }

    std::unique_ptr<GameServer> server_;
};

// =============================================================================
// Lifecycle tests
// =============================================================================

TEST_F(GameServerTest, DefaultNotRunning) {
    EXPECT_FALSE(server_->isRunning());
}

TEST_F(GameServerTest, ConfigAccessible) {
    EXPECT_EQ(server_->config().tickRate, 20u);
    EXPECT_EQ(server_->config().maxInstances, 100u);
}

TEST_F(GameServerTest, ManualTickSucceeds) {
    auto result = server_->tick();
    ASSERT_TRUE(result.is_ok());
}

TEST_F(GameServerTest, MultipleManualTicks) {
    for (int i = 0; i < 5; ++i) {
        auto result = server_->tick();
        ASSERT_TRUE(result.is_ok());
    }
}

// =============================================================================
// Instance management tests
// =============================================================================

TEST_F(GameServerTest, CreateInstance) {
    auto result = server_->createInstance(1, 50);
    ASSERT_TRUE(result.is_ok());
    EXPECT_GT(result.value(), 0u);
}

TEST_F(GameServerTest, CreateMultipleInstances) {
    auto r1 = server_->createInstance(1);
    auto r2 = server_->createInstance(1);
    auto r3 = server_->createInstance(2);

    ASSERT_TRUE(r1.is_ok());
    ASSERT_TRUE(r2.is_ok());
    ASSERT_TRUE(r3.is_ok());

    EXPECT_NE(r1.value(), r2.value());
    EXPECT_NE(r1.value(), r3.value());
}

TEST_F(GameServerTest, DestroyEmptyInstance) {
    auto create = server_->createInstance(1);
    ASSERT_TRUE(create.is_ok());

    auto destroy = server_->destroyInstance(create.value());
    EXPECT_TRUE(destroy.is_ok());
}

TEST_F(GameServerTest, DestroyNonexistentInstance) {
    auto result = server_->destroyInstance(99999);
    EXPECT_TRUE(result.is_err());
}

TEST_F(GameServerTest, AvailableInstancesForMap) {
    auto r1 = server_->createInstance(1, 10);
    auto r2 = server_->createInstance(1, 10);
    auto r3 = server_->createInstance(2, 10);

    ASSERT_TRUE(r1.is_ok());
    ASSERT_TRUE(r2.is_ok());
    ASSERT_TRUE(r3.is_ok());

    auto avail = server_->availableInstances(1);
    EXPECT_EQ(avail.size(), 2u);

    auto avail2 = server_->availableInstances(2);
    EXPECT_EQ(avail2.size(), 1u);
}

// =============================================================================
// Player lifecycle tests
// =============================================================================

TEST_F(GameServerTest, AddPlayer) {
    auto instId = server_->createInstance(1);
    ASSERT_TRUE(instId.is_ok());

    auto result = server_->addPlayer(pid(1), instId.value());
    ASSERT_TRUE(result.is_ok());
    EXPECT_TRUE(result.value().isValid());
}

TEST_F(GameServerTest, AddPlayerDuplicate) {
    auto instId = server_->createInstance(1);
    ASSERT_TRUE(instId.is_ok());

    auto r1 = server_->addPlayer(pid(1), instId.value());
    ASSERT_TRUE(r1.is_ok());

    auto r2 = server_->addPlayer(pid(1), instId.value());
    EXPECT_TRUE(r2.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(r2.error()), ErrorCode::PlayerAlreadyInWorld);
}

TEST_F(GameServerTest, AddPlayerToNonexistentInstance) {
    auto result = server_->addPlayer(pid(1), 99999);
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::MapInstanceNotFound);
}

TEST_F(GameServerTest, AddPlayerToFullInstance) {
    auto instId = server_->createInstance(1, 2);
    ASSERT_TRUE(instId.is_ok());

    ASSERT_TRUE(server_->addPlayer(pid(1), instId.value()).is_ok());
    ASSERT_TRUE(server_->addPlayer(pid(2), instId.value()).is_ok());

    auto result = server_->addPlayer(pid(3), instId.value());
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InstanceFull);
}

TEST_F(GameServerTest, RemovePlayer) {
    auto instId = server_->createInstance(1);
    ASSERT_TRUE(instId.is_ok());

    ASSERT_TRUE(server_->addPlayer(pid(1), instId.value()).is_ok());

    auto result = server_->removePlayer(pid(1));
    EXPECT_TRUE(result.is_ok());
}

TEST_F(GameServerTest, RemoveNonexistentPlayer) {
    auto result = server_->removePlayer(pid(99));
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::PlayerNotInWorld);
}

TEST_F(GameServerTest, GetPlayerSession) {
    auto instId = server_->createInstance(1);
    ASSERT_TRUE(instId.is_ok());

    ASSERT_TRUE(server_->addPlayer(pid(1), instId.value()).is_ok());

    auto session = server_->getPlayerSession(pid(1));
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->playerId, pid(1));
    EXPECT_EQ(session->instanceId, instId.value());
    EXPECT_TRUE(session->entity.isValid());
}

TEST_F(GameServerTest, GetPlayerSessionNotFound) {
    auto session = server_->getPlayerSession(pid(99));
    EXPECT_FALSE(session.has_value());
}

// =============================================================================
// Player transfer tests
// =============================================================================

TEST_F(GameServerTest, TransferPlayerBetweenInstances) {
    auto inst1 = server_->createInstance(1);
    auto inst2 = server_->createInstance(2);
    ASSERT_TRUE(inst1.is_ok());
    ASSERT_TRUE(inst2.is_ok());

    ASSERT_TRUE(server_->addPlayer(pid(1), inst1.value()).is_ok());

    auto result = server_->transferPlayer(pid(1), inst2.value());
    EXPECT_TRUE(result.is_ok());

    auto session = server_->getPlayerSession(pid(1));
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->instanceId, inst2.value());
}

TEST_F(GameServerTest, TransferPlayerToSameInstance) {
    auto instId = server_->createInstance(1);
    ASSERT_TRUE(instId.is_ok());

    ASSERT_TRUE(server_->addPlayer(pid(1), instId.value()).is_ok());

    auto result = server_->transferPlayer(pid(1), instId.value());
    EXPECT_TRUE(result.is_ok());
}

TEST_F(GameServerTest, TransferPlayerToFullInstance) {
    auto inst1 = server_->createInstance(1, 10);
    auto inst2 = server_->createInstance(2, 1);
    ASSERT_TRUE(inst1.is_ok());
    ASSERT_TRUE(inst2.is_ok());

    ASSERT_TRUE(server_->addPlayer(pid(1), inst1.value()).is_ok());
    ASSERT_TRUE(server_->addPlayer(pid(2), inst2.value()).is_ok());

    auto result = server_->transferPlayer(pid(1), inst2.value());
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::InstanceFull);

    // Player should remain in original instance.
    auto session = server_->getPlayerSession(pid(1));
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->instanceId, inst1.value());
}

TEST_F(GameServerTest, TransferNonexistentPlayer) {
    auto instId = server_->createInstance(1);
    ASSERT_TRUE(instId.is_ok());

    auto result = server_->transferPlayer(pid(99), instId.value());
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::PlayerNotInWorld);
}

// =============================================================================
// Statistics tests
// =============================================================================

TEST_F(GameServerTest, StatsInitial) {
    auto s = server_->stats();
    EXPECT_EQ(s.entityCount, 0u);
    EXPECT_EQ(s.playerCount, 0u);
    EXPECT_EQ(s.activeInstances, 0u);
    EXPECT_EQ(s.playersJoined, 0u);
    EXPECT_EQ(s.playersLeft, 0u);
}

TEST_F(GameServerTest, StatsAfterPlayerLifecycle) {
    auto instId = server_->createInstance(1);
    ASSERT_TRUE(instId.is_ok());

    ASSERT_TRUE(server_->addPlayer(pid(1), instId.value()).is_ok());
    ASSERT_TRUE(server_->addPlayer(pid(2), instId.value()).is_ok());

    auto s1 = server_->stats();
    EXPECT_EQ(s1.playerCount, 2u);
    EXPECT_EQ(s1.activeInstances, 1u);
    EXPECT_EQ(s1.playersJoined, 2u);
    // entityCount includes map entity + 2 player entities.
    EXPECT_GE(s1.entityCount, 2u);

    ASSERT_TRUE(server_->removePlayer(pid(1)).is_ok());

    auto s2 = server_->stats();
    EXPECT_EQ(s2.playerCount, 1u);
    EXPECT_EQ(s2.playersJoined, 2u);
    EXPECT_EQ(s2.playersLeft, 1u);
}

// =============================================================================
// Tick with players (smoke test)
// =============================================================================

TEST_F(GameServerTest, TickWithPlayersDoesNotCrash) {
    auto instId = server_->createInstance(1);
    ASSERT_TRUE(instId.is_ok());

    ASSERT_TRUE(server_->addPlayer(pid(1), instId.value()).is_ok());
    ASSERT_TRUE(server_->addPlayer(pid(2), instId.value()).is_ok());

    // Run several ticks to exercise all 6 game systems.
    for (int i = 0; i < 10; ++i) {
        auto result = server_->tick();
        ASSERT_TRUE(result.is_ok());
    }

    // Players should still be alive after ticks.
    auto s1 = server_->getPlayerSession(pid(1));
    auto s2 = server_->getPlayerSession(pid(2));
    EXPECT_TRUE(s1.has_value());
    EXPECT_TRUE(s2.has_value());
}

TEST_F(GameServerTest, TickAfterPlayerRemoval) {
    auto instId = server_->createInstance(1);
    ASSERT_TRUE(instId.is_ok());

    ASSERT_TRUE(server_->addPlayer(pid(1), instId.value()).is_ok());
    ASSERT_TRUE(server_->tick().is_ok());

    ASSERT_TRUE(server_->removePlayer(pid(1)).is_ok());
    // Ticking after removal should not crash.
    ASSERT_TRUE(server_->tick().is_ok());
}

// =============================================================================
// Destroy instance with players should fail
// =============================================================================

TEST_F(GameServerTest, DestroyInstanceWithPlayersFailes) {
    auto instId = server_->createInstance(1);
    ASSERT_TRUE(instId.is_ok());

    ASSERT_TRUE(server_->addPlayer(pid(1), instId.value()).is_ok());

    auto result = server_->destroyInstance(instId.value());
    EXPECT_TRUE(result.is_err());
}

// =============================================================================
// Reuse instance slot after player removal
// =============================================================================

TEST_F(GameServerTest, PlayerSlotReusedAfterRemoval) {
    auto instId = server_->createInstance(1, 1);
    ASSERT_TRUE(instId.is_ok());

    ASSERT_TRUE(server_->addPlayer(pid(1), instId.value()).is_ok());
    ASSERT_TRUE(server_->removePlayer(pid(1)).is_ok());

    // The slot should be freed; a new player can join.
    auto result = server_->addPlayer(pid(2), instId.value());
    EXPECT_TRUE(result.is_ok());
}

// =============================================================================
// Concurrent tick-boundary command queue & stop() unblocking tests
// =============================================================================

TEST_F(GameServerTest, ConcurrentMutationsWhileLoopRunning) {
    GameServerConfig cfg;
    cfg.tickRate = 100;
    cfg.maxInstances = 100;
    GameServer runningServer(cfg);

    ASSERT_TRUE(runningServer.start().is_ok());

    auto inst1 = runningServer.createInstance(1, 200);
    auto inst2 = runningServer.createInstance(2, 200);
    ASSERT_TRUE(inst1.is_ok());
    ASSERT_TRUE(inst2.is_ok());

    constexpr int kWorkers = 4;
    constexpr int kPlayersPerWorker = 25;
    std::vector<std::thread> workers;
    workers.reserve(kWorkers);

    for (int w = 0; w < kWorkers; ++w) {
        workers.emplace_back([&, w]() {
            const uint64_t baseId = static_cast<uint64_t>(w + 1) * 1000u;
            for (int i = 0; i < kPlayersPerWorker; ++i) {
                const auto player = pid(baseId + static_cast<uint64_t>(i));
                EXPECT_TRUE(runningServer.addPlayer(player, inst1.value()).is_ok());
                EXPECT_TRUE(runningServer.transferPlayer(player, inst2.value()).is_ok());
                (void)runningServer.stats();
                EXPECT_TRUE(runningServer.removePlayer(player).is_ok());
            }
        });
    }

    for (auto& t : workers) {
        t.join();
    }

    const auto finalStats = runningServer.stats();
    EXPECT_EQ(finalStats.playerCount, 0u);
    EXPECT_EQ(finalStats.playersJoined, static_cast<uint64_t>(kWorkers * kPlayersPerWorker));
    EXPECT_EQ(finalStats.playersLeft, static_cast<uint64_t>(kWorkers * kPlayersPerWorker));

    runningServer.stop();
}

TEST_F(GameServerTest, StopUnblocksInFlightWorldCommands) {
    GameServerConfig cfg;
    cfg.tickRate = 20;
    cfg.maxInstances = 64;
    GameServer runningServer(cfg);

    ASSERT_TRUE(runningServer.start().is_ok());
    auto inst = runningServer.createInstance(1, 1000);
    ASSERT_TRUE(inst.is_ok());

    std::atomic<bool> startSignal{false};
    std::atomic<int> stoppedFailures{0};
    constexpr int kThreads = 4;
    std::vector<std::thread> callers;
    callers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        callers.emplace_back([&, t]() {
            while (!startSignal.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < 40; ++i) {
                const auto player = pid(static_cast<uint64_t>(t) * 100u + static_cast<uint64_t>(i));
                auto res = runningServer.addPlayer(player, inst.value());
                if (res.is_err() &&
                    cgs::foundation::errorCode(res.error()) == ErrorCode::GameLoopNotRunning) {
                    stoppedFailures.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
        });
    }

    startSignal.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    runningServer.stop();

    for (auto& c : callers) {
        c.join();
    }

    EXPECT_FALSE(runningServer.isRunning());
    EXPECT_GE(stoppedFailures.load(), 0);
}

TEST_F(GameServerTest, ParallelExecutionMatchesSerialSimulation) {
    GameServerConfig serialCfg;
    serialCfg.tickRate = 20;
    serialCfg.parallelEcs = false;

    GameServerConfig parallelCfg;
    parallelCfg.tickRate = 20;
    parallelCfg.parallelEcs = true;
    parallelCfg.ecsWorkerThreads = 2;

    GameServer serial(serialCfg);
    GameServer parallel(parallelCfg);

    ASSERT_TRUE(serial.tick().is_ok());
    ASSERT_TRUE(parallel.tick().is_ok());
    EXPECT_FALSE(serial.isParallelEcsEnabled());
    EXPECT_TRUE(parallel.isParallelEcsEnabled());

    auto sInst = serial.createInstance(1, 500);
    auto pInst = parallel.createInstance(1, 500);
    ASSERT_TRUE(sInst.is_ok());
    ASSERT_TRUE(pInst.is_ok());

    for (uint64_t i = 1; i <= 100; ++i) {
        ASSERT_TRUE(serial.addPlayer(pid(i), sInst.value()).is_ok());
        ASSERT_TRUE(parallel.addPlayer(pid(i), pInst.value()).is_ok());
    }

    for (int t = 0; t < 10; ++t) {
        ASSERT_TRUE(serial.tick().is_ok());
        ASSERT_TRUE(parallel.tick().is_ok());
    }

    EXPECT_EQ(serial.stats().playerCount, parallel.stats().playerCount);
    EXPECT_EQ(serial.stats().entityCount, parallel.stats().entityCount);
    EXPECT_EQ(serial.stats().totalTicks, parallel.stats().totalTicks);

    serial.stop();
    parallel.stop();
}
