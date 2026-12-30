/// @file game_server.cpp
/// @brief GameServer implementation orchestrating ECS world simulation,
///        player session management, and 6 game systems.

#include "cgs/service/game_server.hpp"

#include "cgs/ecs/component_storage.hpp"
#include "cgs/ecs/entity.hpp"
#include "cgs/ecs/entity_manager.hpp"
#include "cgs/ecs/system_scheduler.hpp"
#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/foundation/game_result.hpp"
#include "cgs/foundation/job_scheduler.hpp"
#include "cgs/game/ai_components.hpp"
#include "cgs/game/ai_system.hpp"
#include "cgs/game/combat_components.hpp"
#include "cgs/game/combat_system.hpp"
#include "cgs/game/components.hpp"
#include "cgs/game/inventory_components.hpp"
#include "cgs/game/inventory_system.hpp"
#include "cgs/game/object_system.hpp"
#include "cgs/game/quest_components.hpp"
#include "cgs/game/quest_system.hpp"
#include "cgs/game/world_components.hpp"
#include "cgs/game/world_system.hpp"
#include "cgs/service/dbproxy_grpc.hpp"
#include "cgs/service/game_loop.hpp"
#include "cgs/service/map_instance_manager.hpp"
#include "cgs/service/persistence_manager.hpp"
#include "cgs/service/write_ahead_log.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <future>
#include <kcenon/thread/concurrent/concurrent_queue.h>
#include <locale>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <utility>

namespace cgs::service {

using cgs::foundation::ErrorCode;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;
using cgs::foundation::PlayerId;

namespace {

void appendU32LE(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

void appendU64LE(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

void appendF32LE(std::vector<uint8_t>& out, float v) {
    appendU32LE(out, std::bit_cast<uint32_t>(v));
}

uint32_t readU32LE(std::span<const uint8_t> buf, std::size_t off) noexcept {
    uint32_t v = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        v |= static_cast<uint32_t>(buf[off + i]) << (i * 8);
    }
    return v;
}

uint64_t readU64LE(std::span<const uint8_t> buf, std::size_t off) noexcept {
    uint64_t v = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(buf[off + i]) << (i * 8);
    }
    return v;
}

float readF32LE(std::span<const uint8_t> buf, std::size_t off) noexcept {
    return std::bit_cast<float>(readU32LE(buf, off));
}

}  // namespace

std::vector<uint8_t> encodePlayerState(const PlayerStateSnapshot& state) {
    std::vector<uint8_t> out;
    out.reserve(kEncodedPlayerStateBytes);
    appendU64LE(out, state.playerId.value());
    appendU32LE(out, state.instanceId);
    appendU32LE(out, state.mapId);
    appendF32LE(out, state.x);
    appendF32LE(out, state.y);
    appendF32LE(out, state.z);
    appendU32LE(out, static_cast<uint32_t>(state.health));
    appendU32LE(out, static_cast<uint32_t>(state.maxHealth));
    return out;
}

std::optional<PlayerStateSnapshot> decodePlayerState(std::span<const uint8_t> bytes) {
    if (bytes.size() < kEncodedPlayerStateBytes) {
        return std::nullopt;
    }
    PlayerStateSnapshot state;
    state.playerId = PlayerId(readU64LE(bytes, 0));
    state.instanceId = readU32LE(bytes, 8);
    state.mapId = readU32LE(bytes, 12);
    state.x = readF32LE(bytes, 16);
    state.y = readF32LE(bytes, 20);
    state.z = readF32LE(bytes, 24);
    state.health = static_cast<int32_t>(readU32LE(bytes, 28));
    state.maxHealth = static_cast<int32_t>(readU32LE(bytes, 32));
    return state;
}

// -- Impl --------------------------------------------------------------------

struct GameServer::Impl {
    struct WorldCommand {
        std::function<void()> execute;
        std::function<void()> failOnStop;
    };

    GameServerConfig config;

    // ECS core
    cgs::ecs::EntityManager entities;
    cgs::ecs::SystemScheduler scheduler;

    // Component storages (core)
    cgs::ecs::ComponentStorage<cgs::game::Transform> transforms;
    cgs::ecs::ComponentStorage<cgs::game::Identity> identities;
    cgs::ecs::ComponentStorage<cgs::game::Stats> stats;
    cgs::ecs::ComponentStorage<cgs::game::Movement> movements;

    // Component storages (world)
    cgs::ecs::ComponentStorage<cgs::game::MapInstance> mapInstances;
    cgs::ecs::ComponentStorage<cgs::game::MapMembership> memberships;
    cgs::ecs::ComponentStorage<cgs::game::VisibilityRange> visibilityRanges;
    cgs::ecs::ComponentStorage<cgs::game::Zone> zones;

    // Component storages (combat)
    cgs::ecs::ComponentStorage<cgs::game::SpellCast> spellCasts;
    cgs::ecs::ComponentStorage<cgs::game::AuraHolder> auraHolders;
    cgs::ecs::ComponentStorage<cgs::game::DamageEvent> damageEvents;
    cgs::ecs::ComponentStorage<cgs::game::ThreatList> threatLists;

    // Component storages (AI)
    cgs::ecs::ComponentStorage<cgs::game::AIBrain> aiBrains;

    // Component storages (quest)
    cgs::ecs::ComponentStorage<cgs::game::QuestLog> questLogs;
    cgs::ecs::ComponentStorage<cgs::game::QuestEvent> questEvents;

    // Component storages (inventory)
    cgs::ecs::ComponentStorage<cgs::game::Inventory> inventories;
    cgs::ecs::ComponentStorage<cgs::game::Equipment> equipment;
    cgs::ecs::ComponentStorage<cgs::game::DurabilityEvent> durabilityEvents;

    // Service-level components
    GameLoop gameLoop;
    MapInstanceManager instanceManager;
    std::unique_ptr<cgs::foundation::GameJobScheduler> ecsJobScheduler;
    std::atomic<bool> parallelEcsActive{false};

    // Tick-boundary command queue isolating ECS mutations to the tick thread.
    kcenon::thread::detail::concurrent_queue<WorldCommand> commandQueue;
    mutable std::shared_mutex commandLifecycleMutex;
    mutable std::mutex inlineWorldMutex;
    bool storagesRegistered = false;
    bool ecsInitialized = false;
    std::atomic<bool> stopping{false};
    std::atomic<std::thread::id> tickThreadId{};
    std::atomic<std::size_t> cachedEntityCount{0};

    // Player session tracking
    mutable std::mutex playerMutex;
    std::unordered_map<PlayerId, PlayerSession> playerSessions;

    // Instance ID → map entity mapping (avoids scanning component storage).
    std::unordered_map<uint32_t, cgs::ecs::Entity> instanceEntities;

    // Counters
    std::atomic<uint64_t> playersJoined{0};
    std::atomic<uint64_t> playersLeft{0};

    // Runtime callbacks (guarded separately from playerMutex / worldMutex).
    mutable std::mutex persistenceCbMu;
    std::function<void(const WalEntry&)> persistenceCallback;
    mutable std::mutex aoiCbMu;
    std::function<void(const std::vector<PlayerStateSnapshot>&)> aoiTickCallback;

    explicit Impl(GameServerConfig cfg)
        : config(std::move(cfg)), gameLoop(config.tickRate), instanceManager(config.maxInstances) {
        registerStorages();
    }

    /// Register all component storages with the EntityManager for
    /// automatic cleanup on entity destruction.
    void registerStorages() {
        if (storagesRegistered) {
            return;
        }
        storagesRegistered = true;
        entities.RegisterStorage(&transforms);
        entities.RegisterStorage(&identities);
        entities.RegisterStorage(&stats);
        entities.RegisterStorage(&movements);
        entities.RegisterStorage(&mapInstances);
        entities.RegisterStorage(&memberships);
        entities.RegisterStorage(&visibilityRanges);
        entities.RegisterStorage(&zones);
        entities.RegisterStorage(&spellCasts);
        entities.RegisterStorage(&auraHolders);
        entities.RegisterStorage(&damageEvents);
        entities.RegisterStorage(&threatLists);
        entities.RegisterStorage(&aiBrains);
        entities.RegisterStorage(&questLogs);
        entities.RegisterStorage(&questEvents);
        entities.RegisterStorage(&inventories);
        entities.RegisterStorage(&equipment);
        entities.RegisterStorage(&durabilityEvents);
    }

    void configureParallelExecutor() {
        const uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
        const uint32_t workers =
            config.ecsWorkerThreads > 0 ? config.ecsWorkerThreads : std::min(4u, std::max(2u, hw));
        if (!config.parallelEcs || workers <= 1u) {
            scheduler.EnableParallelExecution(false);
            scheduler.SetParallelExecutor({});
            parallelEcsActive.store(false, std::memory_order_release);
            return;
        }

        if (!ecsJobScheduler) {
            ecsJobScheduler = std::make_unique<cgs::foundation::GameJobScheduler>(workers);
        }

        auto* jobSched = ecsJobScheduler.get();
        scheduler.SetParallelExecutor([jobSched](const std::vector<std::function<void()>>& tasks) {
            if (tasks.empty()) {
                return;
            }
            if (tasks.size() == 1) {
                tasks[0]();
                return;
            }

            std::vector<cgs::foundation::GameJobScheduler::JobId> jobIds;
            jobIds.reserve(tasks.size() - 1);
            for (std::size_t i = 1; i < tasks.size(); ++i) {
                auto res = jobSched->schedule(tasks[i], cgs::foundation::JobPriority::Critical);
                if (res.is_ok()) {
                    jobIds.push_back(res.value());
                } else {
                    tasks[i]();
                }
            }

            tasks[0]();
            for (const auto id : jobIds) {
                (void)jobSched->wait(id);
            }
        });
        scheduler.EnableParallelExecution(true);
        parallelEcsActive.store(true, std::memory_order_release);
    }

    /// Register all 6 game systems with the scheduler.
    [[nodiscard]] bool registerSystems() {
        // PreUpdate stage
        scheduler.Register<cgs::game::WorldSystem>(
            transforms, memberships, mapInstances, visibilityRanges, zones, config.spatialCellSize);

        // Update stage
        scheduler.Register<cgs::game::ObjectUpdateSystem>(transforms, movements);

        scheduler.Register<cgs::game::CombatSystem>(
            spellCasts, auraHolders, damageEvents, stats, threatLists);

        scheduler.Register<cgs::game::AISystem>(
            aiBrains, transforms, movements, stats, threatLists, config.aiTickInterval);

        // PostUpdate stage
        scheduler.Register<cgs::game::QuestSystem>(questLogs, questEvents);

        scheduler.Register<cgs::game::InventorySystem>(inventories, equipment, durabilityEvents);

        configureParallelExecutor();
        return scheduler.Build();
    }

    GameResult<void> ensureEcsInitialized() {
        if (!ecsInitialized) {
            registerStorages();
            if (!registerSystems()) {
                return GameResult<void>::err(
                    makeError(ErrorCode::SystemSchedulerBuildFailed,
                              "failed to build system scheduler: " + scheduler.GetLastError()));
            }
            ecsInitialized = true;
        } else if (config.parallelEcs && !ecsJobScheduler) {
            configureParallelExecutor();
        }
        return GameResult<void>::ok(std::monostate{});
    }

    void drainCommands() {
        while (auto cmd = commandQueue.try_dequeue()) {
            if (cmd->execute) {
                cmd->execute();
            }
        }
    }

    void failPendingCommands() {
        while (auto cmd = commandQueue.try_dequeue()) {
            if (cmd->failOnStop) {
                cmd->failOnStop();
            }
        }
    }

    template <typename T, typename Fn>
    GameResult<T> executeWorldCommand(Fn&& fn) {
        if (std::this_thread::get_id() == tickThreadId.load(std::memory_order_acquire)) {
            auto res = fn();
            cachedEntityCount.store(entities.Count(), std::memory_order_release);
            return res;
        }

        std::shared_lock lock(commandLifecycleMutex);
        if (stopping.load(std::memory_order_acquire)) {
            return GameResult<T>::err(
                makeError(ErrorCode::GameLoopNotRunning, "game server is stopping"));
        }

        if (!gameLoop.isRunning()) {
            std::lock_guard inlineLock(inlineWorldMutex);
            auto res = fn();
            cachedEntityCount.store(entities.Count(), std::memory_order_release);
            return res;
        }

        auto promise = std::make_shared<std::promise<GameResult<T>>>();
        auto future = promise->get_future();

        WorldCommand cmd;
        cmd.execute = [promise, func = std::forward<Fn>(fn)]() mutable {
            try {
                promise->set_value(func());
            } catch (...) {
                promise->set_value(
                    GameResult<T>::err(makeError(ErrorCode::GameServerError, "command threw")));
            }
        };
        cmd.failOnStop = [promise]() mutable {
            promise->set_value(GameResult<T>::err(
                makeError(ErrorCode::GameLoopNotRunning, "game server stopped")));
        };
        commandQueue.enqueue(std::move(cmd));
        lock.unlock();
        gameLoop.wake();

        return future.get();
    }

    /// Find the map entity for a given instanceId (tick/inline thread only).
    std::optional<cgs::ecs::Entity> findMapEntity(uint32_t instanceId) const {
        auto it = instanceEntities.find(instanceId);
        if (it == instanceEntities.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    GameResult<uint32_t> createInstanceDirect(uint32_t mapId, uint32_t maxPlayers) {
        auto result =
            instanceManager.createInstance(mapId, cgs::game::MapType::OpenWorld, maxPlayers);
        if (result.is_err()) {
            return result;
        }

        auto mapEntity = entities.Create();
        cgs::game::MapInstance comp;
        comp.mapId = mapId;
        comp.instanceId = result.value();
        mapInstances.Add(mapEntity, comp);

        instanceEntities.emplace(result.value(), mapEntity);
        return result;
    }

    GameResult<void> destroyInstanceDirect(uint32_t instanceId) {
        auto destroyResult = instanceManager.destroyInstance(instanceId);
        if (destroyResult.is_err()) {
            return destroyResult;
        }

        auto mapEntity = findMapEntity(instanceId);
        if (mapEntity.has_value()) {
            entities.Destroy(*mapEntity);
        }
        instanceEntities.erase(instanceId);
        return GameResult<void>::ok(std::monostate{});
    }

    GameResult<cgs::ecs::Entity> addPlayerDirect(PlayerId playerId,
                                                 uint32_t instanceId,
                                                 const PlayerStateSnapshot* overrideState = nullptr,
                                                 bool emitWal = true) {
        {
            std::lock_guard lock(playerMutex);
            if (playerSessions.contains(playerId)) {
                return GameResult<cgs::ecs::Entity>::err(
                    makeError(ErrorCode::PlayerAlreadyInWorld, "player is already in the world"));
            }
        }

        auto instanceInfo = instanceManager.getInstance(instanceId);
        if (!instanceInfo.has_value()) {
            return GameResult<cgs::ecs::Entity>::err(
                makeError(ErrorCode::MapInstanceNotFound, "map instance not found"));
        }

        if (!instanceManager.addPlayer(instanceId)) {
            return GameResult<cgs::ecs::Entity>::err(
                makeError(ErrorCode::InstanceFull, "map instance is full or not active"));
        }

        auto mapEntity = findMapEntity(instanceId);
        if (!mapEntity.has_value()) {
            (void)instanceManager.removePlayer(instanceId);
            return GameResult<cgs::ecs::Entity>::err(
                makeError(ErrorCode::MapInstanceNotFound, "map entity not found in ECS"));
        }

        auto entity = entities.Create();

        cgs::game::Transform transform;
        if (overrideState != nullptr) {
            transform.position = {overrideState->x, overrideState->y, overrideState->z};
        }
        transforms.Add(entity, transform);

        cgs::game::Identity identity;
        identity.guid = cgs::game::GenerateGUID();
        identity.type = cgs::game::ObjectType::Player;
        identities.Add(entity, std::move(identity));

        cgs::game::Stats playerStats;
        playerStats.health = overrideState != nullptr ? overrideState->health : 100;
        playerStats.maxHealth = overrideState != nullptr ? overrideState->maxHealth : 100;
        playerStats.mana = 100;
        playerStats.maxMana = 100;
        stats.Add(entity, playerStats);

        cgs::game::Movement movement;
        movement.baseSpeed = 7.0f;
        movement.speed = 7.0f;
        movements.Add(entity, movement);

        cgs::game::MapMembership membership;
        membership.mapEntity = *mapEntity;
        memberships.Add(entity, membership);

        cgs::game::QuestLog questLog;
        questLogs.Add(entity, std::move(questLog));

        cgs::game::Inventory inventory;
        inventory.Initialize();
        inventories.Add(entity, std::move(inventory));

        cgs::game::Equipment equip;
        equipment.Add(entity, std::move(equip));

        PlayerSession session;
        session.playerId = playerId;
        session.entity = entity;
        session.instanceId = instanceId;

        std::size_t currentCount = 0;
        {
            std::lock_guard lock(playerMutex);
            playerSessions.emplace(playerId, session);
            currentCount = playerSessions.size();
        }

        playersJoined.fetch_add(1, std::memory_order_relaxed);
        cgs::foundation::GameMetrics::instance().setGauge("cgs_ccu",
                                                          static_cast<double>(currentCount));

        if (emitWal) {
            PlayerStateSnapshot snap;
            snap.playerId = playerId;
            snap.instanceId = instanceId;
            snap.mapId = instanceInfo->mapId;
            snap.x = transform.position.x;
            snap.y = transform.position.y;
            snap.z = transform.position.z;
            snap.health = playerStats.health;
            snap.maxHealth = playerStats.maxHealth;
            emitWalEntry(playerId, WalOperation::PlayerJoin, snap);
        }

        return GameResult<cgs::ecs::Entity>::ok(entity);
    }

    GameResult<void> removePlayerDirect(PlayerId playerId, bool emitWal = true) {
        PlayerSession session;
        std::size_t currentCount = 0;
        {
            std::lock_guard lock(playerMutex);
            auto it = playerSessions.find(playerId);
            if (it == playerSessions.end()) {
                return GameResult<void>::err(
                    makeError(ErrorCode::PlayerNotInWorld, "player is not in the world"));
            }
            session = it->second;
            playerSessions.erase(it);
            currentCount = playerSessions.size();
        }

        const auto snapOpt = captureEntitySnapshot(session);

        (void)instanceManager.removePlayer(session.instanceId);
        entities.Destroy(session.entity);

        playersLeft.fetch_add(1, std::memory_order_relaxed);
        cgs::foundation::GameMetrics::instance().setGauge("cgs_ccu",
                                                          static_cast<double>(currentCount));

        if (emitWal && snapOpt.has_value()) {
            emitWalEntry(playerId, WalOperation::PlayerLeave, *snapOpt);
        }

        return GameResult<void>::ok(std::monostate{});
    }

    GameResult<void> transferPlayerDirect(PlayerId playerId, uint32_t targetInstanceId) {
        PlayerSession session;
        {
            std::lock_guard lock(playerMutex);
            auto it = playerSessions.find(playerId);
            if (it == playerSessions.end()) {
                return GameResult<void>::err(
                    makeError(ErrorCode::PlayerNotInWorld, "player is not in the world"));
            }
            session = it->second;
        }

        if (session.instanceId == targetInstanceId) {
            return GameResult<void>::ok(std::monostate{});
        }

        if (!instanceManager.addPlayer(targetInstanceId)) {
            return GameResult<void>::err(
                makeError(ErrorCode::InstanceFull, "target instance is full or not active"));
        }

        auto targetMapEntity = findMapEntity(targetInstanceId);
        if (!targetMapEntity.has_value()) {
            (void)instanceManager.removePlayer(targetInstanceId);
            return GameResult<void>::err(
                makeError(ErrorCode::MapInstanceNotFound, "target map entity not found in ECS"));
        }

        (void)instanceManager.removePlayer(session.instanceId);

        if (memberships.Has(session.entity)) {
            auto& membership = memberships.Get(session.entity);
            membership.mapEntity = *targetMapEntity;
            membership.zoneId = 0;
        }

        {
            std::lock_guard lock(playerMutex);
            auto it = playerSessions.find(playerId);
            if (it != playerSessions.end()) {
                it->second.instanceId = targetInstanceId;
            }
        }

        session.instanceId = targetInstanceId;
        if (auto snap = captureEntitySnapshot(session); snap.has_value()) {
            emitWalEntry(playerId, WalOperation::StateUpdate, *snap);
        }

        return GameResult<void>::ok(std::monostate{});
    }

    PlayerStateSnapshot captureEntitySnapshotValue(const PlayerSession& session) const {
        PlayerStateSnapshot snap;
        snap.playerId = session.playerId;
        snap.instanceId = session.instanceId;
        if (auto inst = instanceManager.getInstance(session.instanceId); inst.has_value()) {
            snap.mapId = inst->mapId;
        }
        if (transforms.Has(session.entity)) {
            const auto& pos = transforms.Get(session.entity).position;
            snap.x = pos.x;
            snap.y = pos.y;
            snap.z = pos.z;
        }
        if (stats.Has(session.entity)) {
            const auto& st = stats.Get(session.entity);
            snap.health = st.health;
            snap.maxHealth = st.maxHealth;
        }
        return snap;
    }

    std::optional<PlayerStateSnapshot> captureEntitySnapshot(const PlayerSession& session) const {
        return captureEntitySnapshotValue(session);
    }

    void emitWalEntry(PlayerId playerId, WalOperation op, const PlayerStateSnapshot& snap) const {
        std::function<void(const WalEntry&)> cb;
        {
            std::lock_guard lock(persistenceCbMu);
            cb = persistenceCallback;
        }
        if (!cb) {
            return;
        }
        WalEntry entry;
        entry.playerId = playerId;
        entry.operation = op;
        entry.data = encodePlayerState(snap);
        cb(entry);
    }

    std::vector<PlayerStateSnapshot> snapshotAllPlayersDirect() const {
        std::vector<PlayerSession> sessionsCopy;
        {
            std::lock_guard lock(playerMutex);
            sessionsCopy.reserve(playerSessions.size());
            for (const auto& [_, session] : playerSessions) {
                sessionsCopy.push_back(session);
            }
        }
        std::vector<PlayerStateSnapshot> out;
        out.reserve(sessionsCopy.size());
        for (const auto& session : sessionsCopy) {
            out.push_back(captureEntitySnapshotValue(session));
        }
        return out;
    }

    void invokeAoiTickCallback() const {
        std::function<void(const std::vector<PlayerStateSnapshot>&)> cb;
        {
            std::lock_guard lock(aoiCbMu);
            cb = aoiTickCallback;
        }
        if (!cb) {
            return;
        }
        auto snapshots = snapshotAllPlayersDirect();
        if (!snapshots.empty()) {
            cb(snapshots);
        }
    }

    GameResult<void> setPlayerPositionDirect(PlayerId playerId,
                                             float x,
                                             float y,
                                             float z,
                                             float dirX,
                                             float dirY,
                                             float dirZ,
                                             float speed) {
        std::optional<PlayerSession> session;
        {
            std::lock_guard lock(playerMutex);
            if (auto it = playerSessions.find(playerId); it != playerSessions.end()) {
                session = it->second;
            }
        }
        if (!session.has_value()) {
            return GameResult<void>::err(
                makeError(ErrorCode::PlayerNotInWorld, "player is not in the world"));
        }

        if (transforms.Has(session->entity)) {
            transforms.Get(session->entity).position = {x, y, z};
        }
        if (movements.Has(session->entity)) {
            auto& mv = movements.Get(session->entity);
            mv.direction = {dirX, dirY, dirZ};
            mv.speed = speed;
            mv.state =
                speed > 0.0f ? cgs::game::MovementState::Running : cgs::game::MovementState::Idle;
        }

        emitWalEntry(playerId, WalOperation::StateUpdate, captureEntitySnapshotValue(*session));
        return GameResult<void>::ok(std::monostate{});
    }

    GameResult<int32_t> applyPlayerDamageDirect(PlayerId playerId, int32_t damage) {
        std::optional<PlayerSession> session;
        {
            std::lock_guard lock(playerMutex);
            if (auto it = playerSessions.find(playerId); it != playerSessions.end()) {
                session = it->second;
            }
        }
        if (!session.has_value()) {
            return GameResult<int32_t>::err(
                makeError(ErrorCode::PlayerNotInWorld, "player is not in the world"));
        }

        int32_t remaining = 0;
        if (stats.Has(session->entity)) {
            auto& st = stats.Get(session->entity);
            st.SetHealth(st.health - damage);
            remaining = st.health;
        }

        emitWalEntry(playerId, WalOperation::StateUpdate, captureEntitySnapshotValue(*session));
        return GameResult<int32_t>::ok(remaining);
    }

    GameResult<void> ensureInstanceDirect(uint32_t instanceId,
                                          uint32_t mapId,
                                          uint32_t maxPlayers) {
        if (findMapEntity(instanceId).has_value()) {
            return GameResult<void>::ok(std::monostate{});
        }
        auto res = instanceManager.ensureInstance(
            instanceId, mapId, cgs::game::MapType::OpenWorld, maxPlayers);
        if (res.is_err()) {
            return GameResult<void>::err(res.error());
        }
        auto mapEntity = entities.Create();
        cgs::game::MapInstance comp;
        comp.mapId = mapId;
        comp.instanceId = instanceId;
        mapInstances.Add(mapEntity, comp);
        instanceEntities.emplace(instanceId, mapEntity);
        return GameResult<void>::ok(std::monostate{});
    }

    GameResult<void> restorePlayerStateDirect(const PlayerStateSnapshot& state) {
        const uint32_t instId = state.instanceId > 0 ? state.instanceId : 1u;
        const uint32_t mapId = state.mapId > 0 ? state.mapId : 1u;
        if (auto instRes = ensureInstanceDirect(instId, mapId, 100); instRes.is_err()) {
            return instRes;
        }

        std::optional<PlayerSession> existing;
        {
            std::lock_guard lock(playerMutex);
            if (auto it = playerSessions.find(state.playerId); it != playerSessions.end()) {
                existing = it->second;
            }
        }

        if (!existing.has_value()) {
            auto addRes = addPlayerDirect(state.playerId, instId, &state, false);
            return addRes.is_ok() ? GameResult<void>::ok(std::monostate{})
                                  : GameResult<void>::err(addRes.error());
        }

        if (existing->instanceId != instId && instanceManager.addPlayer(instId)) {
            if (auto targetMap = findMapEntity(instId); targetMap.has_value()) {
                (void)instanceManager.removePlayer(existing->instanceId);
                if (memberships.Has(existing->entity)) {
                    memberships.Get(existing->entity).mapEntity = *targetMap;
                }
                std::lock_guard lock(playerMutex);
                if (auto it = playerSessions.find(state.playerId); it != playerSessions.end()) {
                    it->second.instanceId = instId;
                }
            } else {
                (void)instanceManager.removePlayer(instId);
            }
        }

        if (transforms.Has(existing->entity)) {
            transforms.Get(existing->entity).position = {state.x, state.y, state.z};
        }
        if (stats.Has(existing->entity)) {
            auto& st = stats.Get(existing->entity);
            st.maxHealth = state.maxHealth > 0 ? state.maxHealth : 100;
            st.SetHealth(state.health);
        }
        return GameResult<void>::ok(std::monostate{});
    }
};

// -- Construction / destruction / move ----------------------------------------

GameServer::GameServer(GameServerConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

GameServer::~GameServer() {
    if (impl_ && impl_->gameLoop.isRunning()) {
        stop();
    }
}

GameServer::GameServer(GameServer&&) noexcept = default;
GameServer& GameServer::operator=(GameServer&&) noexcept = default;

// -- Lifecycle ----------------------------------------------------------------

GameResult<void> GameServer::start() {
    std::unique_lock lock(impl_->commandLifecycleMutex);
    if (impl_->gameLoop.isRunning()) {
        return GameResult<void>::err(
            makeError(ErrorCode::GameLoopAlreadyRunning, "game server is already running"));
    }

    if (auto initRes = impl_->ensureEcsInitialized(); initRes.is_err()) {
        return initRes;
    }

    impl_->stopping.store(false, std::memory_order_release);

    impl_->gameLoop.setTickCallback([this](float dt) {
        impl_->tickThreadId.store(std::this_thread::get_id(), std::memory_order_release);
        impl_->drainCommands();
        impl_->scheduler.Execute(dt);
        impl_->entities.FlushDeferred();
        impl_->cachedEntityCount.store(impl_->entities.Count(), std::memory_order_release);
        impl_->invokeAoiTickCallback();
    });

    impl_->gameLoop.setIdleCallback([this]() {
        impl_->tickThreadId.store(std::this_thread::get_id(), std::memory_order_release);
        impl_->drainCommands();
        impl_->cachedEntityCount.store(impl_->entities.Count(), std::memory_order_release);
    });

    // Register tick metrics with Prometheus-compatible histogram.
    auto& metrics = cgs::foundation::GameMetrics::instance();
    metrics.registerHistogram("cgs_tick_ms", cgs::foundation::HistogramBuckets::defaultLatency());

    impl_->gameLoop.setMetricsCallback([&metrics](const cgs::service::TickMetrics& tm) {
        auto ms = static_cast<double>(tm.updateTime.count()) / 1000.0;
        metrics.recordHistogram("cgs_tick_ms", ms);
        metrics.setGauge("cgs_tick_budget_utilization", static_cast<double>(tm.budgetUtilization));
    });

    if (!impl_->gameLoop.start()) {
        return GameResult<void>::err(
            makeError(ErrorCode::GameLoopAlreadyRunning, "failed to start game loop"));
    }

    return GameResult<void>::ok(std::monostate{});
}

void GameServer::stop() {
    impl_->stopping.store(true, std::memory_order_release);
    impl_->gameLoop.stop();
    impl_->tickThreadId.store(std::thread::id{}, std::memory_order_release);

    std::unique_lock lock(impl_->commandLifecycleMutex);
    impl_->failPendingCommands();
    impl_->scheduler.EnableParallelExecution(false);
    impl_->scheduler.SetParallelExecutor({});
    impl_->ecsJobScheduler.reset();
    impl_->parallelEcsActive.store(false, std::memory_order_release);
    impl_->cachedEntityCount.store(impl_->entities.Count(), std::memory_order_release);
    impl_->stopping.store(false, std::memory_order_release);
}

bool GameServer::isRunning() const noexcept {
    return impl_->gameLoop.isRunning();
}

// -- Manual tick --------------------------------------------------------------

GameResult<void> GameServer::tick() {
    if (impl_->gameLoop.isRunning()) {
        return GameResult<void>::err(makeError(ErrorCode::GameLoopAlreadyRunning,
                                               "cannot tick manually while game loop is running"));
    }

    std::lock_guard inlineLock(impl_->inlineWorldMutex);

    // Ensure systems are wired on first manual tick.
    if (auto initRes = impl_->ensureEcsInitialized(); initRes.is_err()) {
        return initRes;
    }

    impl_->gameLoop.setTickCallback([this](float dt) {
        impl_->drainCommands();
        impl_->scheduler.Execute(dt);
        impl_->entities.FlushDeferred();
        impl_->cachedEntityCount.store(impl_->entities.Count(), std::memory_order_release);
        impl_->invokeAoiTickCallback();
    });

    (void)impl_->gameLoop.tick();
    return GameResult<void>::ok(std::monostate{});
}

// -- Instance management ------------------------------------------------------

GameResult<uint32_t> GameServer::createInstance(uint32_t mapId, uint32_t maxPlayers) {
    return impl_->executeWorldCommand<uint32_t>(
        [this, mapId, maxPlayers]() { return impl_->createInstanceDirect(mapId, maxPlayers); });
}

GameResult<void> GameServer::destroyInstance(uint32_t instanceId) {
    return impl_->executeWorldCommand<void>(
        [this, instanceId]() { return impl_->destroyInstanceDirect(instanceId); });
}

std::vector<uint32_t> GameServer::availableInstances(uint32_t mapId) const {
    return impl_->instanceManager.findAvailableInstances(mapId);
}

// -- Player lifecycle ---------------------------------------------------------

GameResult<cgs::ecs::Entity> GameServer::addPlayer(PlayerId playerId, uint32_t instanceId) {
    return impl_->executeWorldCommand<cgs::ecs::Entity>(
        [this, playerId, instanceId]() { return impl_->addPlayerDirect(playerId, instanceId); });
}

GameResult<void> GameServer::removePlayer(PlayerId playerId) {
    return impl_->executeWorldCommand<void>(
        [this, playerId]() { return impl_->removePlayerDirect(playerId); });
}

std::optional<PlayerSession> GameServer::getPlayerSession(PlayerId playerId) const {
    std::lock_guard lock(impl_->playerMutex);

    auto it = impl_->playerSessions.find(playerId);
    if (it == impl_->playerSessions.end()) {
        return std::nullopt;
    }
    return it->second;
}

GameResult<void> GameServer::transferPlayer(PlayerId playerId, uint32_t targetInstanceId) {
    return impl_->executeWorldCommand<void>([this, playerId, targetInstanceId]() {
        return impl_->transferPlayerDirect(playerId, targetInstanceId);
    });
}

// -- Gameplay state mutations & persistence hooks -----------------------------

GameResult<void> GameServer::setPlayerPosition(
    PlayerId playerId, float x, float y, float z, float dirX, float dirY, float dirZ, float speed) {
    return impl_->executeWorldCommand<void>([this, playerId, x, y, z, dirX, dirY, dirZ, speed]() {
        return impl_->setPlayerPositionDirect(playerId, x, y, z, dirX, dirY, dirZ, speed);
    });
}

GameResult<int32_t> GameServer::applyPlayerDamage(PlayerId playerId, int32_t damage) {
    return impl_->executeWorldCommand<int32_t>(
        [this, playerId, damage]() { return impl_->applyPlayerDamageDirect(playerId, damage); });
}

std::optional<PlayerStateSnapshot> GameServer::getPlayerState(PlayerId playerId) const {
    auto res = const_cast<Impl*>(impl_.get())
                   ->executeWorldCommand<std::optional<PlayerStateSnapshot>>([this, playerId]() {
                       std::optional<PlayerSession> session;
                       {
                           std::lock_guard lock(impl_->playerMutex);
                           if (auto it = impl_->playerSessions.find(playerId);
                               it != impl_->playerSessions.end()) {
                               session = it->second;
                           }
                       }
                       if (!session.has_value()) {
                           return GameResult<std::optional<PlayerStateSnapshot>>::ok(std::nullopt);
                       }
                       return GameResult<std::optional<PlayerStateSnapshot>>::ok(
                           impl_->captureEntitySnapshotValue(*session));
                   });
    return res.is_ok() ? res.value() : std::nullopt;
}

std::vector<PlayerStateSnapshot> GameServer::snapshotAllPlayers() const {
    auto res = const_cast<Impl*>(impl_.get())
                   ->executeWorldCommand<std::vector<PlayerStateSnapshot>>([this]() {
                       return GameResult<std::vector<PlayerStateSnapshot>>::ok(
                           impl_->snapshotAllPlayersDirect());
                   });
    return res.is_ok() ? res.value() : std::vector<PlayerStateSnapshot>{};
}

GameResult<void> GameServer::restorePlayerState(const PlayerStateSnapshot& state) {
    return impl_->executeWorldCommand<void>(
        [this, state]() { return impl_->restorePlayerStateDirect(state); });
}

void GameServer::setPersistenceCallback(std::function<void(const WalEntry&)> callback) {
    std::lock_guard lock(impl_->persistenceCbMu);
    impl_->persistenceCallback = std::move(callback);
}

void GameServer::setAoiTickCallback(
    std::function<void(const std::vector<PlayerStateSnapshot>&)> callback) {
    std::lock_guard lock(impl_->aoiCbMu);
    impl_->aoiTickCallback = std::move(callback);
}

// -- Statistics ---------------------------------------------------------------

GameServerStats GameServer::stats() const {
    GameServerStats s;

    auto loopMetrics = impl_->gameLoop.lastMetrics();
    s.totalTicks = loopMetrics.tickNumber;
    s.lastUpdateTimeMs =
        static_cast<float>(
            std::chrono::duration_cast<std::chrono::microseconds>(loopMetrics.updateTime).count()) /
        1000.0f;
    s.lastBudgetUtilization = loopMetrics.budgetUtilization;

    s.entityCount = impl_->cachedEntityCount.load(std::memory_order_acquire);

    {
        std::lock_guard lock(impl_->playerMutex);
        s.playerCount = impl_->playerSessions.size();
    }

    s.activeInstances = impl_->instanceManager.instanceCount(InstanceState::Active);
    s.drainingInstances = impl_->instanceManager.instanceCount(InstanceState::Draining);

    s.playersJoined = impl_->playersJoined.load(std::memory_order_relaxed);
    s.playersLeft = impl_->playersLeft.load(std::memory_order_relaxed);

    return s;
}

const GameServerConfig& GameServer::config() const noexcept {
    return impl_->config;
}

bool GameServer::isParallelEcsEnabled() const noexcept {
    return impl_->parallelEcsActive.load(std::memory_order_acquire) &&
           impl_->scheduler.IsParallelExecutionEnabled();
}

GameResult<void> attachGamePersistence(GameServer& gameServer,
                                       PersistenceManager& persistence,
                                       std::shared_ptr<DBProxyGrpcClient> dbProxy) {
    auto schemaInitialized = std::make_shared<std::atomic<bool>>(false);

    auto startRes = persistence.start(
        [&gameServer]() -> std::vector<PlayerSnapshot> {
            auto states = gameServer.snapshotAllPlayers();
            std::vector<PlayerSnapshot> out;
            out.reserve(states.size());
            for (const auto& s : states) {
                PlayerSnapshot p;
                p.playerId = s.playerId;
                p.instanceId = s.instanceId;
                p.data = encodePlayerState(s);
                out.push_back(std::move(p));
            }
            return out;
        },
        [&gameServer](const Snapshot& snap) {
            for (const auto& p : snap.players) {
                PlayerStateSnapshot s;
                if (auto dec = decodePlayerState(p.data); dec.has_value()) {
                    s = *dec;
                } else {
                    s.playerId = p.playerId;
                    s.instanceId = p.instanceId > 0 ? p.instanceId : 1u;
                }
                (void)gameServer.restorePlayerState(s);
            }
        },
        [&gameServer](const WalEntry& entry) {
            if (entry.operation == WalOperation::PlayerLeave) {
                (void)gameServer.removePlayer(entry.playerId);
                return;
            }
            PlayerStateSnapshot s;
            if (auto dec = decodePlayerState(entry.data); dec.has_value()) {
                s = *dec;
            } else {
                s.playerId = entry.playerId;
                s.instanceId = 1u;
            }
            (void)gameServer.restorePlayerState(s);
        });

    if (startRes.is_err()) {
        return startRes;
    }

    gameServer.setPersistenceCallback([&persistence,
                                       dbProxy = std::move(dbProxy),
                                       schemaInitialized](const WalEntry& entry) {
        (void)persistence.recordChange(entry);
        if (!dbProxy || !dbProxy->isConnected()) {
            return;
        }
        if (!schemaInitialized->exchange(true, std::memory_order_acq_rel)) {
            (void)dbProxy->execute(
                "CREATE TABLE IF NOT EXISTS cgs_player_states ("
                "player_id BIGINT PRIMARY KEY, instance_id INTEGER NOT NULL, "
                "x DOUBLE PRECISION NOT NULL, y DOUBLE PRECISION NOT NULL, "
                "z DOUBLE PRECISION NOT NULL, health INTEGER NOT NULL);");
        }
        if (entry.operation == WalOperation::PlayerLeave) {
            (void)dbProxy->execute("DELETE FROM cgs_player_states WHERE player_id = " +
                                   std::to_string(entry.playerId.value()) + ";");
            return;
        }
        auto stateOpt = decodePlayerState(entry.data);
        if (!stateOpt.has_value()) {
            return;
        }
        const auto& s = *stateOpt;
        const double sx = std::isfinite(s.x) ? static_cast<double>(s.x) : 0.0;
        const double sy = std::isfinite(s.y) ? static_cast<double>(s.y) : 0.0;
        const double sz = std::isfinite(s.z) ? static_cast<double>(s.z) : 0.0;
        std::ostringstream sql;
        sql.imbue(std::locale::classic());
        sql << "INSERT INTO cgs_player_states (player_id, instance_id, x, y, z, health) VALUES ("
            << s.playerId.value() << ", " << s.instanceId << ", " << sx << ", " << sy << ", " << sz
            << ", " << s.health
            << ") ON CONFLICT(player_id) DO UPDATE SET instance_id=excluded.instance_id, "
            << "x=excluded.x, y=excluded.y, z=excluded.z, health=excluded.health;";
        (void)dbProxy->execute(sql.str());
    });

    return GameResult<void>::ok(std::monostate{});
}

}  // namespace cgs::service
