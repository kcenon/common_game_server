# Roadmap

This document tracks the implementation milestones for `common_game_server`.
For released features, see [`../CHANGELOG.md`](../CHANGELOG.md). For active
development, see [GitHub Issues](https://github.com/kcenon/common_game_server/issues).

## Current Status

| Version | Status | Released |
|---------|--------|----------|
| 0.1.0 | Released | 2026-02-03 |
| 2.0.0 | Released (Clean kcenon 2.0.0 Redesign) | 2026-12-28 |

## Completed Milestones

### M1: Foundation Integration -- Done

- [x] Project bootstrap (CMake, CI)
- [x] 7 foundation adapters wrapping the kcenon ecosystem
- [x] `GameResult<T>` (`kcenon::common::Result<T>`) and negative `ErrorCode` band `[-2599, -1000]`
- [x] DI container (`ServiceLocator` -> `kcenon::common::di::service_container`) and event bus

### M2: Core ECS -- Done

- [x] `EntityManager` with 24-bit ID + 8-bit version recycling
- [x] `ComponentStorage<T>` with `SparseSet` storage
- [x] `Query<Components...>` with C++20 concepts
- [x] `SystemScheduler` with DAG dependencies and parallel execution
- [x] Benchmark: 10K entities iterated in 0.010 ms median (6-system tick 0.11 ms median)

### M3: Game Logic -- Done

- [x] ObjectSystem, CombatSystem, WorldSystem, AISystem (BehaviorTree), QuestSystem, InventorySystem

### M4: Microservices -- Done

- [x] AuthServer (JWT HS256/RS256, audit logging, persistent DB stores)
- [x] GatewayServer + `GatewayNetworkRuntime` (TCP/WebSocket/QUIC/DTLS, rate limiting, remote gRPC routing)
- [x] GameServer (20 Hz world simulation, map instances)
- [x] LobbyServer (ELO matchmaking, party management)
- [x] DBProxyServer (`connection_pool`, LRU cache, read replica routing, wire-bound prepared statements)
- [x] Shared `cgs_service_runner` (`http_server` health probes, gRPC/HTTP2+TLS transport, WAL + snapshots)

### M5: Plugin System -- Done

- [x] `IPlugin` interface and `PluginManager` with dependency resolution
- [x] Development-only hot reload (`CGS_HOT_RELOAD`)
- [x] Plugin event communication via event bus and reference MMORPG plugin

### M6: Production Readiness -- Done

- [x] Kubernetes manifests (HPA, StatefulSet, PDB, ConfigMap)
- [x] Prometheus metrics + Grafana dashboards
- [x] TLS 1.3 enforcement (gRPC/HTTP2, QUIC, DTLS, TCP-TLS)
- [x] Chaos testing harness, CVE scanning, and full GitHub Actions CI/CD pipeline

### M7: Documentation Alignment -- Done

- [x] Archive legacy SDLC docs to `docs/archive/sdlc/`
- [x] Bilingual core documentation (English + Korean)
- [x] Root governance files, ADR records, Doxygen integration (`doxygen-awesome` theme)
- [x] v2.0.0 Apache-2.0 legal notices (`LICENSE-THIRD-PARTY`, `NOTICES`, `docs/SOUP.md`) and benchmark refresh

### M8: Stability Polish -- Done

- [x] Clean v2.0.0 API surface and CI verification across Ubuntu 24.04 (Debug/Release/Coverage) and macOS 15 (Release)
- [x] 1,351 unit + integration tests and 11 runnable tutorial examples verified on every PR

### M9: Multi-Backend Database (PostgreSQL + SQLite) -- Done

- [x] SQLite 3 backend with wire-bound `?` prepared statements (`PreparedStatement::compile`)
- [x] PostgreSQL 14+ backend (`libpqxx` 7.9.2) with wire-bound `$1..$N` prepared statements
- [x] Persistent `DatabaseUserRepository` and `DatabaseTokenStore` for `AuthServer`
- [x] `database_system` 2.0.0 `connection_pool` and RAII `pooled_connection` leases
- Note: Experimental `USE_REDIS` and `USE_MONGODB` backends are intentionally excluded from v2.0.0.

### M10: Distributed Tracing -- Done

- [x] `kcenon::monitoring::distributed_tracer` + `zipkin_exporter` integration in `GameMetrics`
- [x] `kcenon::logger::otlp::otel_context_storage` correlation propagation in `GameLogger`
- [x] End-to-end W3C `traceparent` header propagation across Gateway and all gRPC microservice hops

### M11: v2.0.0 Clean kcenon Ecosystem Redesign (#153) -- Done

- [x] Phase 1 (#154): CMake 3.24+, OpenSSL 3.5+, 7 stable kcenon 2.0.0 systems, Conan 2 removed
- [x] Phase 2 (#155): Foundation adapters unified on kcenon 2.0.0 (`Result<T>`, DI, config/watcher, circuit breaker, typed thread pool, token bucket, logger/audit/signal, monitoring/tracing, `value_container` MessagePack/JSON)
- [x] Phase 3 (#156): `database_system` pooling, SQLite + PostgreSQL Auth/DBProxy, `http_server` health probes
- [x] Phase 4 (#157): Inter-service gRPC over HTTP/2+TLS mesh, client QUIC/DTLS/backpressure, Gateway decoupling
- [x] Phase 5 (#158): Bilingual v2.0.0 docs, Apache-2.0 legal compliance, SOUP, and verified v2.0.0 benchmarks

## Future Directions (Post-2.0)

- Evaluate stable 2.x releases of `messaging_system` / `file_trans_system` once graduated out of alpha/beta
- Additional CI matrix coverage (Windows MSVC 2022, Linux ARM64)
- Automated multi-node Kubernetes soak & latency regression dashboards

## See Also

- [`FEATURES.md`](FEATURES.md) -- Currently shipping features
- [`../CHANGELOG.md`](../CHANGELOG.md) -- Release history
- [`../VERSIONING.md`](../VERSIONING.md) -- Versioning policy
- [`adr/`](adr/) -- Architecture Decision Records
