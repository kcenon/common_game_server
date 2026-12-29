# Architecture

> **English** · [한국어](ARCHITECTURE.kr.md)

This document describes the high-level architecture of `common_game_server`.
For internal details of specific subsystems, see the [`advanced/`](advanced/)
directory.

## Layered Model

`common_game_server` is organized as 6 layers, with strict downward dependency
flow. Higher layers may depend on lower layers, but never the reverse.

```
+-------------------------------------------------------------------+
|  Layer 6: PLUGIN LAYER                                             |
|  ----------------------------------------------------------------- |
|  MMORPG / Battle Royale / RTS / Custom plugins                     |
|  Hot reload (dev), dependency resolution, event communication      |
+-------------------------------------------------------------------+
|  Layer 5: GAME LOGIC LAYER                                         |
|  ----------------------------------------------------------------- |
|  Object · Combat · World · AI (BehaviorTree) · Quest · Inventory   |
+-------------------------------------------------------------------+
|  Layer 4: CORE ECS LAYER                                           |
|  ----------------------------------------------------------------- |
|  EntityManager · ComponentPool (SparseSet) · SystemScheduler (DAG) |
|  Query (compile-time concepts) · Parallel execution                |
+-------------------------------------------------------------------+
|  Layer 3: SERVICE LAYER                                            |
|  ----------------------------------------------------------------- |
|  AuthServer · GatewayServer · GameServer · LobbyServer · DBProxy   |
|  HTTP/2+TLS gRPC mesh, GatewayNetworkRuntime, cgs_service_runner   |
+-------------------------------------------------------------------+
|  Layer 2: FOUNDATION ADAPTER LAYER                                 |
|  ----------------------------------------------------------------- |
|  GameLogger · GameNetworkManager · GameDatabase · GameJobScheduler |
|  GameMetrics · GameSerializer · ConfigManager · ServiceLocator     |
|  GameResult<T> (kcenon::common::Result<T>), ErrorCode [-2599..-1000]|
+-------------------------------------------------------------------+
|  Layer 1: 7 STABLE KCENON 2.0.0 FOUNDATION SYSTEMS                 |
|  ----------------------------------------------------------------- |
|  common_system (Tier 0) · thread_system · container_system         |
|  logger_system · monitoring_system · database_system (PG + SQLite) |
|  network_system (Zero-Asio, OpenSSL 3.5+)                          |
+-------------------------------------------------------------------+
```

## Layer Responsibilities

### Layer 1 -- 7 Stable kcenon 2.0.0 Foundation Systems

External dependencies resolved via `cmake/kcenon_deps.cmake` (installed
packages, sibling checkouts, vcpkg, or pinned 2.0.0 FetchContent SHAs).
Alpha/beta/experimental modules (`messaging_system`, `file_trans_system`,
Redis, MongoDB) are strictly excluded. See [`../DEPENDENCY_MATRIX.md`](../DEPENDENCY_MATRIX.md).

**Key principle**: `common_game_server` does not modify or fork the foundation
systems. All ecosystem improvements are upstreamed to the respective repos.

### Layer 2 -- Foundation Adapter Layer

Thin PIMPL wrappers translating kcenon 2.0.0 APIs into game-server-friendly
facades without leaking kcenon networking or OpenSSL headers into public APIs.

**Why a wrapper layer?**
1. Game-specific domain facades (`GameLogger`, `GameNetworkManager`, `GameDatabase`, `GameMetrics`, `GameSerializer`)
2. Consistent error model (`cgs::foundation::GameResult<T>` = `kcenon::common::Result<T>`, negative `ErrorCode` band `[-2599, -1000]`)
3. Compact 6-byte `[4B length][2B opcode]` wire framing and backpressure control
4. Insulation from upstream ABI/header changes

Headers: [`include/cgs/foundation/`](../include/cgs/foundation/)
Implementation: [`src/foundation/`](../src/foundation/)
Detail: [`advanced/FOUNDATION_ADAPTERS.md`](advanced/FOUNDATION_ADAPTERS.md)

### Layer 3 -- Service Layer

Five microservices, each a standalone executable communicating over a
persistent multiplexed **HTTP/2+TLS gRPC mesh** (`ServiceRpcServer` /
`ServiceRpcClient`):

| Service | gRPC / Client Port | Health Port | Role |
|---------|--------------------|-------------|------|
| GatewayServer | TCP `8080`, WS `8081` (optional QUIC/DTLS) | `9100` | Client routing, rate limiting, remote gRPC delegation via `GatewayNetworkRuntime` |
| AuthServer | gRPC `9001` | `9101` | JWT HS256/RS256 authentication, SQLite/PostgreSQL stores, audit logging |
| LobbyServer | gRPC `9002` | `9102` | ELO matchmaking, party management, region queues |
| DBProxyServer | gRPC `9003` | `9103` | `database_system` connection pool, LRU cache, read replicas, wire-bound SQL |
| GameServer | gRPC `9010` | `9110` | 20 Hz ECS world simulation, map instances, RoundRobin-balanced nodes |

All services share `cgs_service_runner` ([`src/services/runner/`](../src/services/runner/)),
which handles:
- YAML config loading (`kcenon::common::config`)
- Signal handling (SIGINT, SIGTERM) and LIFO graceful shutdown hooks
- HTTP health/readiness/metrics endpoints (`/healthz`, `/readyz`, `/metrics` via `kcenon::network::core::http_server`)
- Shared inter-service gRPC over HTTP/2+TLS (`ServiceRpcServer` / `ServiceRpcClient` with W3C `traceparent` propagation)
- WAL + MessagePack snapshots (`PersistenceManager`)

Implementation: [`src/services/`](../src/services/)
Detail: [`adr/ADR-004-microservice-decomposition.md`](adr/ADR-004-microservice-decomposition.md)

### Layer 4 — Core ECS Layer

Data-oriented Entity-Component System.

**Key types**:
- `EntityManager` — entity creation/destruction, version recycling
- `ComponentPool<T>` — sparse-set storage for component type T
- `SystemScheduler` — DAG-based system ordering with parallel execution
- `Query<Components...>` — compile-time-checked component iteration

**Performance characteristics**:
- Cache-friendly SoA component layout
- O(1) entity lookup, O(1) component add/remove
- 10,000 entities processed in <5 ms (single tick)

Headers: [`include/cgs/ecs/`](../include/cgs/ecs/)
Implementation: [`src/ecs/`](../src/ecs/)
Detail: [`advanced/ECS_DEEP_DIVE.md`](advanced/ECS_DEEP_DIVE.md) ·
[`adr/ADR-002-entity-component-system.md`](adr/ADR-002-entity-component-system.md)

### Layer 5 — Game Logic Layer

Concrete ECS systems implementing canonical game-server features:

| System | Components | Purpose |
|--------|-----------|---------|
| ObjectSystem | Position, Velocity, Rotation | Entity transforms |
| CombatSystem | Health, Attack, Defense | Damage resolution |
| WorldSystem | MapInstance, Region | World state and zones |
| AISystem | BehaviorTree, AIState | NPC decision making |
| QuestSystem | QuestProgress, QuestObjective | Quest tracking |
| InventorySystem | Inventory, ItemSlot | Player inventory |

These are reference implementations — plugins can replace or extend them.

Headers: [`include/cgs/game/`](../include/cgs/game/)
Implementation: [`src/game/`](../src/game/)

### Layer 6 — Plugin Layer

User-authored game logic, dynamically loaded.

**Lifecycle**:
1. `PluginManager::load(path)` — opens shared library, calls `cgs_create_plugin()`
2. `GamePlugin::on_load(ctx)` — plugin initialization
3. `GamePlugin::on_tick(dt)` — called every world tick (50 ms)
4. `GamePlugin::on_unload()` — cleanup before shared library close

**Hot reload** (`CGS_HOT_RELOAD=ON`, dev only):
- File watcher monitors `plugins/` directory
- On change: gracefully unloads old version, loads new
- State migration via plugin-defined `serialize`/`deserialize` hooks

**Sample plugin**: `src/plugins/mmorpg/` — full MMORPG game loop reference.

Headers: [`include/cgs/plugin/`](../include/cgs/plugin/)
Implementation: [`src/plugins/`](../src/plugins/)
Detail: [`adr/ADR-003-plugin-hot-reload.md`](adr/ADR-003-plugin-hot-reload.md)

## Cross-Cutting Concerns

### Error Handling

Every fallible operation returns `cgs::foundation::GameResult<T>` (a direct
alias for `kcenon::common::Result<T>`). Exceptions are forbidden across layer
boundaries. Errors carry a categorized negative `cgs::foundation::ErrorCode`
in `[-2599, -1000]` backed by `cgs_error_category` and are preserved verbatim
across gRPC hops via the `cgs-error-code` trailer.

### Logging & Tracing

All logging flows through `GameLogger` (`kcenon::logger::logger` +
`json_formatter` + `otel_context_storage` + crash-safe `signal_manager`).
W3C `traceparent` headers flow automatically across `ServiceRpcClient` ->
`ServiceRpcServer` into `GameMetrics` (`distributed_tracer` + `zipkin_exporter`)
and `CorrelationScope`.

### Metrics & Health Probes

Every service exposes `/healthz`, `/readyz`, and Prometheus `/metrics` via
`HealthServer` (`kcenon::network::core::http_server`) on ports `9100..9110`,
plus standard gRPC Health Checking (`grpc.health.v1.Health/Check`) on RPC ports.

### Configuration

Each service loads a YAML config file (`deploy/config/*.yaml` or Kubernetes
ConfigMap). Schemas are documented in
[`guides/CONFIGURATION_GUIDE.md`](guides/CONFIGURATION_GUIDE.md). Hot reload
is backed by `kcenon::common::config::config_watcher`.

## Deployment Topology

```
                    ┌─────────────────┐
                    │  Game Clients   │
                    └────────┬────────┘
                             │ TLS 1.3
                    ┌────────▼────────┐
                    │ GatewayServer   │ (n replicas, HPA)
                    └────────┬────────┘
                             │
                    ┌────────┼────────────────┬────────┐
                    │        │                │        │
            ┌───────▼───┐ ┌──▼────┐ ┌───▼──┐ ┌──▼─────┐
            │ AuthServer│ │ Game  │ │ Lobby│ │DBProxy │
            │           │ │Server │ │Server│ │        │
            └───────────┘ └───┬───┘ └──────┘ └────┬───┘
                              │                    │
                              │              ┌─────▼─────┐
                              │              │PostgreSQL │
                              │              └───────────┘
                              │
                       ┌──────▼──────┐
                       │  Plugins    │
                       │ (MMORPG,    │
                       │  custom)    │
                       └─────────────┘
```

Each service is horizontally scalable via Kubernetes HPA. The DBProxy uses
StatefulSet to maintain connection affinity. PDBs ensure availability during
rolling updates.

Manifests: [`deploy/k8s/`](../deploy/k8s/)
Production guide: [`guides/DEPLOYMENT_GUIDE.md`](guides/DEPLOYMENT_GUIDE.md)

## Design Principles

1. **Layer separation** — strict downward dependencies, no upward calls
2. **Result<T, E> everywhere** — no exceptions across layer boundaries
3. **Adapter pattern** — wrap third-party APIs into project-owned interfaces
4. **Data-oriented design** — SoA component layout, cache-friendly iteration
5. **Composition over inheritance** — ECS components, not OOP hierarchies
6. **Plugin first** — game-specific logic lives in plugins, not the framework
7. **Observable by default** — logging, metrics, tracing built into every layer
8. **Cloud-native by default** — Kubernetes manifests are first-class

## See Also

- [`FEATURES.md`](FEATURES.md) — what each layer provides
- [`API_REFERENCE.md`](API_REFERENCE.md) — public APIs per layer
- [`PROJECT_STRUCTURE.md`](PROJECT_STRUCTURE.md) — directory layout
- [`adr/`](adr/) — architectural decisions and rationale
- [`advanced/`](advanced/) — deep dives into specific subsystems
