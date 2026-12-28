# common_game_server

## Overview

Unified C++20 game server framework (v2.0.0) built directly on the **7 stable
kcenon 2.0.0 ecosystem systems** (`common_system`, `thread_system`,
`container_system`, `logger_system`, `monitoring_system`, `database_system`
[PostgreSQL + SQLite], and `network_system` [Zero-Asio, OpenSSL 3.5+]).
Combines a 20 Hz real-time Entity-Component System (ECS), a hot-reloadable
plugin architecture, and 5 horizontally scalable microservices (Auth, Gateway,
Game, Lobby, DBProxy) connected over an HTTP/2+TLS gRPC service mesh.

Alpha/beta/experimental modules (`messaging_system`, `file_trans_system`,
`USE_REDIS`, `USE_MONGODB`) are strictly excluded.

## Architecture

```
include/cgs/
  core/        - Core utility types and result re-exports
  ecs/         - Entity-Component System (EntityManager, SparseSet ComponentStorage,
                 SystemScheduler, Query, Parallel execution)
  foundation/  - Thin adapters over the 7 stable kcenon 2.0.0 systems
                 (GameResult<T>, ErrorCode [-2599..-1000], GameLogger,
                  GameNetworkManager, GameDatabase, GameJobScheduler,
                  GameMetrics, GameSerializer, ConfigManager, ServiceLocator)
  game/        - 6 game logic systems (Object, Combat, World, AI, Quest, Inventory)
  plugin/      - IPlugin boundary, PluginManager, dependency resolution, EventBus
  service/     - Microservices (Auth, Gateway, Game, Lobby, DBProxy),
                 ServiceRpcServer/ServiceRpcClient, GatewayNetworkRuntime,
                 HealthServer, PersistenceManager (WAL + Snapshots)
  cgs.hpp      - Umbrella header
  version.hpp  - Compile-time version macros (2.0.0)
```

Layer model (bottom to top):
1. **7 Stable kcenon 2.0.0 Systems** -- common, thread, container, logger, monitoring, database, network
2. **Foundation Adapter Layer** -- `GameResult<T>` (`kcenon::common::Result<T>`), negative `ErrorCode`, PIMPL hiding kcenon/OpenSSL headers
3. **Service Layer** -- Auth (`9001`), Lobby (`9002`), DBProxy (`9003`), Game (`9010`), Gateway (`8080`/`8081` + optional QUIC/DTLS), shared `cgs_service_runner` (`http_server` health `9100..9110`, gRPC/HTTP2+TLS transport)
4. **Core ECS Layer** -- `EntityManager`, `ComponentStorage` (`SparseSet`), `SystemScheduler`, `Query`, parallel execution
5. **Game Logic Layer** -- Object, Combat, World, AI (BehaviorTree), Quest, Inventory
6. **Plugin Layer** -- `IPlugin` boundary, MMORPG reference plugin, dev-only hot reload

Key abstractions:
- `cgs::foundation::GameResult<T>` -- Alias for `kcenon::common::Result<T>` (no exceptions across boundaries)
- `cgs::foundation::ErrorCode` -- Categorized negative 100-code blocks in `[-2599, -1000]` backed by `cgs_error_category`
- `GameNetworkManager` -- Compact 6-byte `[4B length][2B opcode]` framing over TCP, UDP, WebSocket, QUIC, and DTLS with backpressure queues
- `ServiceRpcServer` / `ServiceRpcClient` -- Persistent multiplexed HTTP/2+TLS gRPC mesh with W3C `traceparent` and exact `ErrorCode` trailer restoration
- `GatewayNetworkRuntime` -- Connects client TCP/WebSocket/QUIC/DTLS sessions to `GatewayServer` and remote Auth/Lobby/Game gRPC services
- `GameDatabase` / `PreparedStatement::compile` -- `database_system` `connection_pool` + wire-bound SQL (`$1..$N` PostgreSQL, `?` SQLite)
- `GameMetrics` / `GameLogger` -- `monitoring_system` metrics/health/distributed tracing + `logger_system` JSON/OTel/audit/crash-safe logging

## Build & Test

```bash
# Configure and build (CMake 3.24+, Ninja recommended, OpenSSL 3.5+ required)
cmake --preset default
cmake --build --preset default -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)
ctest --preset default --output-on-failure -LE benchmark

# Full CI-style build (tests, benchmarks, services, and 11 tutorial examples)
cmake --preset ci
cmake --build --preset ci -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)
ctest --test-dir build-ci --output-on-failure -LE benchmark
```

Key CMake options:
- `CGS_BUILD_TESTS` (ON) -- Unit and integration tests (GoogleTest 1.15.2)
- `CGS_BUILD_BENCHMARKS` (OFF) -- GTest-based performance benchmark suites
- `CGS_BUILD_EXAMPLES` (OFF) -- 11 runnable tutorial examples (`examples/`)
- `CGS_BUILD_SERVICES` (OFF) -- Standalone microservice executables
- `CGS_HOT_RELOAD` (OFF) -- Plugin hot reload (development only)
- `CGS_ENABLE_SANITIZERS` (OFF) -- ASan + UBSan
- `CGS_ENABLE_COVERAGE` (OFF) -- gcov instrumentation
- `CGS_PREFER_LOCAL_KCENON` (auto) -- Prefer local sibling kcenon checkouts over installed packages/FetchContent

Presets: `default`, `debug`, `release`, `asan`, `tsan`, `ci` (Conan 2 removed in v2.0.0).

CI: GitHub Actions -- `ci.yml` (`Lint (clang-format)`, `Ubuntu 24.04 Release`, `Ubuntu 24.04 Debug`, `macOS 15 Release`), `coverage.yml`, `build-Doxygen.yaml`, `GitGuardian`, plus manual `benchmarks.yml`, `load-test.yml`, `chaos-tests.yml`.

## Microservice Default Ports

| Service | Binary | gRPC / Client Port | Health / Metrics Port |
|---------|--------|--------------------|-----------------------|
| Gateway | `cgs_gateway_server` | TCP `8080`, WS `8081` (optional QUIC/DTLS) | `9100` |
| Auth | `cgs_auth_server` | gRPC `9001` | `9101` |
| Lobby | `cgs_lobby_server` | gRPC `9002` | `9102` |
| DBProxy | `cgs_dbproxy_server` | gRPC `9003` | `9103` |
| Game | `cgs_game_server` | gRPC `9010` | `9110` |

## Ecosystem Position

Application-tier framework consuming all 7 stable kcenon 2.0.0 modules:

| Upstream (v2.0.0, Apache-2.0 WITH LLVM-exception) | Used As |
|---|---|
| `common_system` | `Result<T>`, `ErrorCode` category, DI, config/watcher, circuit breaker, event bus |
| `thread_system` | `typed_thread_pool`, `cancellation_token`, lock-free `token_bucket` |
| `container_system` | `value_container` MessagePack/JSON, `container_schema` |
| `logger_system` | `logger`, `json_formatter`, `otel_context_storage`, `signal_manager`, `audit_logger` |
| `monitoring_system` | `performance_monitor`, `health_monitor`, `distributed_tracer`, `zipkin_exporter` |
| `database_system` | `connection_pool`, PostgreSQL + SQLite wire-bound prepared statements |
| `network_system` | Zero-Asio TCP/UDP/WS/QUIC/DTLS, `http_server`, HTTP/2+TLS `grpc_server`/`grpc_client` |

## Dependencies

- **Runtime**: 7 stable kcenon 2.0.0 systems, OpenSSL 3.5.0+, yaml-cpp 0.8.0, SQLite 3, PostgreSQL (`libpq` + `libpqxx` 7.9.2)
- **Dev/Test**: GoogleTest 1.15.2
- **Tooling**: CMake 3.24+, Ninja, clang-format 21.1.8 (CI-enforced), clang-tidy, Doxygen 1.12.0

## Known Constraints

- C++20 required (GCC 13+, Clang 16+, Apple Clang 15+, MSVC 2022+)
- OpenSSL 3.5.0+ required for native QUIC and TLS 1.3 (plaintext HTTP/2/gRPC is disallowed by ADR-028)
- Plugin hot reload is **development-only** -- production builds disable `CGS_HOT_RELOAD`
- World tick rate defaults to 20 Hz (50 ms budget); 10K-entity 6-system tick executes in ~0.11 ms median
- Supported database backends: PostgreSQL and SQLite only (Redis/MongoDB excluded)
- Platform: Ubuntu 24.04 and macOS 15 first-class CI; Windows best-effort
