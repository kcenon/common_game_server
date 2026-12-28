# Features

> **English** · [한국어](FEATURES.kr.md)

A complete capability matrix for `common_game_server`. For the architecture
behind these features, see [`ARCHITECTURE.md`](ARCHITECTURE.md). For
performance numbers, see [`BENCHMARKS.md`](BENCHMARKS.md).

## Feature Overview

| Category | Feature | Status |
|---|---|---|
| **Foundation** | 7 stable kcenon 2.0.0 adapters | Stable |
| | `GameResult<T>` (`kcenon::common::Result<T>`) + negative `ErrorCode` | Stable |
| | DI container (`di::service_container`), config watcher, event bus | Stable |
| | Structured JSON logging, OTel correlation, audit & crash-safe signal flush | Stable |
| | Zero-Asio TCP/UDP/WebSocket/QUIC/DTLS + bounded outbound backpressure | Stable |
| | PostgreSQL + SQLite `connection_pool` & wire-bound `PreparedStatement::compile` | Stable |
| **ECS** | Entity manager with sparse-set storage | Stable |
| | Component pool with SoA layout | Stable |
| | System scheduler with DAG dependencies | Stable |
| | Parallel system execution | Stable |
| | Compile-time component query | Stable |
| **Plugins** | Plugin lifecycle interface (`load`/`tick`/`unload`) | Stable |
| | Hot-reload (development only) | Beta |
| | Dependency resolution between plugins | Stable |
| | Plugin event communication via event bus | Stable |
| | Sample MMORPG plugin | Reference |
| **Microservices** | AuthServer (JWT HS256/RS256, SQLite/PostgreSQL, gRPC `9001`) | Stable |
| | GatewayServer + `GatewayNetworkRuntime` (TCP/WS/QUIC/DTLS, remote gRPC) | Stable |
| | GameServer (20 Hz ECS world simulation, gRPC `9010`, RoundRobin LB) | Stable |
| | LobbyServer (ELO matchmaking, parties, gRPC `9002`) | Stable |
| | DBProxyServer (`connection_pool`, LRU cache, read replicas, gRPC `9003`) | Stable |
| **Game Logic** | Object system | Stable |
| | Combat system | Stable |
| | World system | Stable |
| | AI (BehaviorTree) | Stable |
| | Quest system | Stable |
| | Inventory system | Stable |
| **Security** | JWT RS256 signing & verification | Stable |
| | TLS 1.3 termination | Stable |
| | Token bucket rate limiting | Stable |
| | SQL parameterization (no string concat) | Stable |
| | Input validation at boundary | Stable |
| **Reliability** | Write-Ahead Log (WAL) + snapshots | Stable |
| | Circuit breaker pattern | Stable |
| | Graceful shutdown | Stable |
| | Chaos testing harness | Stable |
| **Cloud-Native** | Dockerfile per service | Stable |
| | Kubernetes manifests (Deployment, Service, HPA, PDB, StatefulSet) | Stable |
| | Prometheus metrics endpoint | Stable |
| | Grafana dashboards | Stable |
| | Health & readiness probes | Stable |
| **Observability** | Structured logging (JSON + OTel context) | Stable |
| | Correlation ID & W3C `traceparent` propagation across gRPC | Stable |
| | Metrics: counters, gauges, histograms (bounded cardinality) | Stable |
| | Distributed tracing (`distributed_tracer` + `zipkin_exporter`) | Stable |
| **Documentation** | Doxygen API docs | Stable |
| | Bilingual (English / Korean) core docs | Stable |
| | ADR records | Stable |
| | Architecture diagrams | Stable |

**Status legend**:
- **Stable** — Production-ready, API is stable within MINOR versions
- **Beta** — Functional but API may change in next MINOR
- **Reference** — Sample implementation, not for production use

## Foundation Adapters (Detail)

`common_game_server` v2.0.0 consumes all 7 stable kcenon 2.0.0 foundation
systems through thin PIMPL facades:

| Adapter | Wraps (kcenon 2.0.0) | Purpose |
|---------|----------------------|---------|
| `GameLogger` | `logger_system` | Structured JSON logging, OTel correlation, crash-safe flush, auth audit log |
| `GameNetworkManager` | `network_system` | Zero-Asio TCP/UDP/WebSocket/QUIC/DTLS, 6-byte framing, backpressure |
| `GameDatabase` | `database_system` | `connection_pool`, PostgreSQL + SQLite wire-bound prepared statements |
| `GameJobScheduler` | `thread_system` | `typed_thread_pool`, `cancellation_token`, non-blocking DAG continuations |
| `GameMetrics` | `monitoring_system` | `performance_monitor`, `health_monitor`, `distributed_tracer`, Prometheus |
| `GameSerializer` | `container_system` | `value_container` MessagePack/JSON serialization, `container_schema` |
| `ConfigManager` / `ServiceLocator` | `common_system` | `GameResult<T>`, negative `ErrorCode`, DI container, config watcher, circuit breaker |

All adapters return `cgs::foundation::GameResult<T>` (`kcenon::common::Result<T>`)
-- no exceptions cross adapter boundaries.

## ECS (Detail)

The Entity-Component System is data-oriented:

- **Entities** are 64-bit IDs with version recycling
- **Components** are stored in `SparseSet`-backed pools (cache-friendly SoA)
- **Systems** are scheduled by a DAG with parallel execution where dependencies allow
- **Queries** use C++20 concepts to enforce compile-time component constraints

Performance: 10K entities processed in <5 ms (see [`BENCHMARKS.md`](BENCHMARKS.md)).

## Plugins (Detail)

Plugins implement `cgs::plugin::GamePlugin`:

```cpp
class GamePlugin {
public:
    virtual Result<void, error_code> on_load(PluginContext&) = 0;
    virtual Result<void, error_code> on_tick(float dt) = 0;
    virtual Result<void, error_code> on_unload() = 0;
};
```

Hot-reload (`CGS_HOT_RELOAD=ON`) is **development only** — production builds
disable it for security and stability.

Sample plugin: `src/plugins/mmorpg/` — a complete reference MMORPG game loop
demonstrating ECS systems, foundation adapters, and event communication.

## Microservices (Detail)

| Service | Default Ports | Key Capabilities |
|---------|---------------|------------------|
| GatewayServer | 8080 (TCP), 8081 (WS), 9100 (health), optional QUIC/DTLS | Client routing, token bucket rate limit, remote gRPC forwarding |
| AuthServer | 9001 (gRPC), 9101 (health) | JWT HS256/RS256, refresh tokens, SQLite/PostgreSQL stores, audit log |
| LobbyServer | 9002 (gRPC), 9102 (health) | ELO matchmaking, party management, region queues |
| DBProxyServer | 9003 (gRPC), 9103 (health) | PostgreSQL + SQLite connection pool, LRU cache, wire-bound SQL |
| GameServer | 9010 (gRPC), 9110 (health) | 20 Hz ECS world simulation, map instances, RoundRobin-balanced nodes |

Each service is a standalone binary configurable via YAML
([`guides/CONFIGURATION_GUIDE.md`](guides/CONFIGURATION_GUIDE.md)). All five
services share `cgs_service_runner` (`src/services/runner/`).

## Performance Targets

| Metric | Target | Verified by |
|--------|--------|-------------|
| Concurrent users (CCU) | 10,000+ per cluster | Load test |
| Message throughput | 300,000+ msg/sec | Benchmark |
| World tick rate | 20 Hz (50 ms) | Continuous |
| Entity processing | 10,000 entities < 5 ms | Benchmark |
| Database p99 latency | < 50 ms | Load test |
| Plugin load time | < 100 ms | Benchmark |

See [`BENCHMARKS.md`](BENCHMARKS.md) for measured numbers and methodology.

## Out-of-Scope (Non-Goals)

The following are intentionally **not** part of `common_game_server`:

- **Client SDK** — This is a server framework. Client integration is left to game studios.
- **Asset pipeline** — Game studios bring their own asset toolchains.
- **Voice chat** — Out of scope; integrate with a third-party SFU if needed.
- **Anti-cheat** — Out of scope; integrate with vendor solutions like EAC.
- **Physics simulation** — ECS supports physics components, but no built-in physics engine. Integrate Bullet/PhysX as a plugin.
- **Rendering** — Server-side only. No client-side rendering code.
- **Persistent world tooling** — World editors and content management are studio-side.

## See Also

- [`ARCHITECTURE.md`](ARCHITECTURE.md) — How these features fit together
- [`API_REFERENCE.md`](API_REFERENCE.md) — Detailed API for each feature
- [`ROADMAP.md`](ROADMAP.md) — Planned features
- [`adr/`](adr/) — Why these features were chosen
