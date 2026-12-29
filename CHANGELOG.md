# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [2.0.0] - 2026-12-28

Clean v2.0.0 architectural redesign built exclusively on the **7 stable kcenon
2.0.0 C++20 ecosystem modules** (`common_system`, `thread_system`,
`container_system`, `logger_system`, `monitoring_system`, `database_system`
[PostgreSQL + SQLite], and `network_system` [Zero-Asio, OpenSSL 3.5+]).
Alpha/beta/experimental modules (`messaging_system`, `file_trans_system`,
Redis, MongoDB) are strictly excluded.

### Added

- **Inter-service gRPC over HTTP/2+TLS mesh** (`ServiceRpcServer` /
  `ServiceRpcClient` in `cgs_service_runner`, plus gRPC server/client adapters
  for `AuthService`, `LobbyService`, `GameService`, and `DBProxyService`) with
  health/reflection endpoints, client-side `RoundRobin`/`PickFirst` load
  balancing, MessagePack `value_container` payloads, W3C `traceparent`
  propagation, and exact CGS negative `ErrorCode` restoration via gRPC trailers
  ([#157](https://github.com/kcenon/common_game_server/issues/157),
  PR [#162](https://github.com/kcenon/common_game_server/pull/162))
- **Client QUIC & DTLS transport + backpressure** in `GameNetworkManager`
  (`Protocol::QUIC` via OpenSSL 3.5 native QUIC, `Protocol::DTLS` with
  stateless cookie exchange, TCP/QUIC stream frame reassembly, default message
  handler fallback, and per-session bounded outbound queues drained via
  `i_session::set_writability_callback`)
- **`GatewayNetworkRuntime`** and remote `AuthGrpcClient` constructor overload
  in `GatewayServer`, decoupling Gateway from embedded in-memory Auth storage
- **Live SQLite + PostgreSQL database backend & persistent Auth stores (M9)**:
  `PreparedStatement::compile(DatabaseType)` wire-protocol parameter binding
  (`$1..$N` PostgreSQL, `?` SQLite), `DatabaseUserRepository`, and
  `DatabaseTokenStore` backed by `database_system` `connection_pool`
  ([#156](https://github.com/kcenon/common_game_server/issues/156),
  PR [#161](https://github.com/kcenon/common_game_server/pull/161))
- **W3C Distributed Tracing (M10)** via `monitoring_system::distributed_tracer`
  + `zipkin_exporter` and `logger_system::otel_context_storage`, plus
  `logger_system::security::audit_logger` in `AuthServer` and crash-safe
  `signal_manager` in `GameLogger`
  ([#155](https://github.com/kcenon/common_game_server/issues/155),
  PR [#160](https://github.com/kcenon/common_game_server/pull/160))
- **Live 5-service distributed mesh integration test** covering DBProxy
  (SQLite), Auth (SQLite), Lobby, 2-node RoundRobin Game cluster, and Gateway
  over TCP + QUIC

### Changed

- Migrated CMake build, `CMakePresets.json`, `vcpkg.json`, and GitHub Actions
  CI to CMake 3.24+, OpenSSL 3.5.0+, `libpqxx` 7.9.2, and the 7 stable kcenon
  2.0.0 systems ([#154](https://github.com/kcenon/common_game_server/issues/154),
  PR [#159](https://github.com/kcenon/common_game_server/pull/159))
- Adopted `kcenon::common::Result<T>` / `VoidResult` directly with negative
  `cgs::foundation::ErrorCode` band `[-2599, -1000]` and `cgs_error_category`
- Delegated DI (`di::service_container`, `di::unified_bootstrapper`), YAML/CLI
  configuration (`config_loader`, `config_watcher`, `cli_config_parser`),
  resilience (`circuit_breaker`), thread scheduling (`typed_thread_pool`,
  `cancellation_token`, lock-free `token_bucket`), serialization
  (`value_container` MessagePack/JSON, `container_schema`), connection pooling
  (`database::core::pool::connection_pool`), and health HTTP server
  (`network::core::http_server`) to kcenon 2.0.0
- Updated `LICENSE-THIRD-PARTY`, `NOTICES`, `docs/SOUP.md`,
  `DEPENDENCY_MATRIX.md`, bilingual documentation, and v2.0.0 benchmarks for
  upstream `Apache-2.0 WITH LLVM-exception` compliance
  ([#158](https://github.com/kcenon/common_game_server/issues/158))

### Removed

- Conan 2 build files and `conan-release`/`conan-debug` CMake presets
- Standalone Asio dependency (replaced by Zero-Asio `network_system` 2.0.0)
- Reinvented custom connection pooling, raw POSIX socket health HTTP server,
  and embedded in-memory `AuthServer` inside `src/services/gateway/main.cpp`

## [0.1.0] - 2026-02-03

### Added

- Initial unified game server framework combining four legacy projects
- 6-layer architecture: Foundation -> Adapters -> Services -> ECS -> Game Logic -> Plugins
- Entity-Component System with `SparseSet` storage, parallel execution, query API
- 5 microservices: Auth (JWT RS256), Gateway, Game, Lobby (ELO), DBProxy
- 7 foundation adapters wrapping the kcenon ecosystem
- Game logic systems: Object, Combat, World, AI (BehaviorTree), Quest, Inventory
- Plugin manager with hot reload, dependency resolution, event communication
- MMORPG reference plugin, WAL + snapshots, circuit breaker, graceful shutdown
- Kubernetes deployment manifests (HPA, StatefulSet, PDB), Prometheus/Grafana
- Bilingual documentation, ADRs, Doxygen API documentation, GitHub Actions CI
