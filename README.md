# Common Game Server

[![CI](https://github.com/kcenon/common_game_server/actions/workflows/ci.yml/badge.svg)](https://github.com/kcenon/common_game_server/actions/workflows/ci.yml)
[![Code Coverage](https://github.com/kcenon/common_game_server/actions/workflows/coverage.yml/badge.svg)](https://github.com/kcenon/common_game_server/actions/workflows/coverage.yml)
[![API Docs](https://github.com/kcenon/common_game_server/actions/workflows/build-Doxygen.yaml/badge.svg)](https://github.com/kcenon/common_game_server/actions/workflows/build-Doxygen.yaml)
[![GitHub Pages](https://img.shields.io/badge/docs-gh--pages-blue)](https://kcenon.github.io/common_game_server/)
[![License](https://img.shields.io/badge/license-BSD%203--Clause-blue.svg)](LICENSE)
[![Language](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](https://en.cppreference.com/w/cpp/20)

> 한국어 문서: [README.kr.md](README.kr.md)

A unified, production-ready C++20 game server framework (v2.0.0) built
directly on the **7 stable [kcenon 2.0.0](docs/ECOSYSTEM.md) foundation
systems** (`common_system`, `thread_system`, `container_system`,
`logger_system`, `monitoring_system`, `database_system`, `network_system`).

## Key Features

- **Entity-Component System (ECS)** -- Data-oriented `SparseSet` design with parallel execution and compile-time component queries
- **Plugin Architecture** -- `IPlugin` boundary with hot-reload (dev), dependency resolution, and event communication
- **Distributed Microservices** -- 5 horizontally scalable services (Auth, Gateway, Game, Lobby, DBProxy) connected over an HTTP/2+TLS gRPC mesh
- **7 Stable kcenon 2.0.0 Adapters** -- Logging, Zero-Asio networking (TCP/UDP/WebSocket/QUIC/DTLS/gRPC), PostgreSQL + SQLite database pooling, threading, monitoring, MessagePack/JSON serialization, and common DI/config/resilience
- **Game Logic Systems** -- Object, Combat, World, AI (BehaviorTree), Quest, Inventory
- **Security** -- JWT HS256/RS256 signing, TLS 1.3 (mandatory on gRPC/QUIC/DTLS), token bucket rate limiting, wire-bound SQL prepared statements, audit logging
- **Reliability** -- WAL + MessagePack snapshots, circuit breaker, graceful shutdown, `http_server` health/metrics probes (`/healthz`, `/readyz`, `/metrics`)
- **Cloud-Native** -- Kubernetes-ready with HPA, StatefulSet, PDB, Prometheus/Grafana
- **Observability** -- Structured JSON logging with OTel correlation, Prometheus exposition, W3C `traceparent` distributed tracing across gRPC hops
- **Doxygen API Docs** -- Auto-generated from source comments

See [`docs/FEATURES.md`](docs/FEATURES.md) for the complete feature matrix.

## Architecture

```
+-------------------------------------------------------------------+
|                      COMMON GAME SERVER                            |
+-------------------------------------------------------------------+
|  Layer 6: PLUGIN LAYER (MMORPG, Battle Royale, RTS, Custom)       |
|           Hot reload, dependency resolution, event communication   |
+-------------------------------------------------------------------+
|  Layer 5: GAME LOGIC LAYER                                         |
|           Object, Combat, World, AI, Quest, Inventory              |
+-------------------------------------------------------------------+
|  Layer 4: CORE ECS LAYER                                           |
|           Entity, Component, System Scheduler, Query, Parallel Exec|
+-------------------------------------------------------------------+
|  Layer 3: SERVICE LAYER                                            |
|           Auth, Gateway, Game, Lobby, DBProxy                      |
+-------------------------------------------------------------------+
|  Layer 2: FOUNDATION ADAPTER LAYER                                 |
|           Result<T,E> pattern, no exceptions                       |
+-------------------------------------------------------------------+
|  Layer 1: 7 KCENON FOUNDATION SYSTEMS                              |
|           common, thread, logger, network, database, container,    |
|           monitoring                                               |
+-------------------------------------------------------------------+
```

Detailed architecture: [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md)

## Ecosystem Position

`common_game_server` v2.0.0 is an **application-tier framework** consuming
all 7 stable kcenon 2.0.0 modules (alpha/beta/experimental modules such as
`messaging_system`, `file_trans_system`, Redis, and MongoDB are excluded).

```
Tier 0  common_system        ◀── Result<T>, DI, config, circuit breaker, event bus
Tier 1  thread_system, container_system
Tier 2  logger_system
Tier 3  monitoring_system, database_system (PostgreSQL + SQLite)
Tier 4  network_system (Zero-Asio TCP/UDP/WS/QUIC/DTLS, HTTP, gRPC/HTTP2+TLS)
App     common_game_server   ◀── this project (v2.0.0)
```

Full ecosystem map: [`docs/ECOSYSTEM.md`](docs/ECOSYSTEM.md) ·
Dependencies: [`DEPENDENCY_MATRIX.md`](DEPENDENCY_MATRIX.md)

## Performance Targets vs. Measured (v2.0.0)

| Metric | Target | Measured (Release) |
|--------|--------|--------------------|
| World Tick Rate (10K entities, 6 systems) | 20 Hz (50 ms budget) | 0.11 ms median / 0.13 ms p99 (9,216 Hz) |
| Entity Component Iteration (10K) | <5 ms | 0.010 ms median / 0.016 ms p99 |
| Message Serialization (64 B frame) | 300K+ msg/sec | 85.3M msg/sec (42.7M round-trip) |
| DBProxy Cache Latency (p99) | <50 ms | 0.090 ms read / 0.115 ms write |
| Plugin Startup Time | <100 ms | 0.0024 ms median / 0.0039 ms p99 |
| 1K CCU Tick Latency (10 instances) | <50 ms P95 | 0.031 ms P95 (4.14 MB RSS delta) |

Detailed benchmarks: [`docs/BENCHMARKS.md`](docs/BENCHMARKS.md)

## Technology Stack

| Component | Technology |
|-----------|------------|
| Language | C++20 |
| Build System | CMake 3.24+ with presets (Ninja recommended) |
| Dependency Resolution | `cmake/kcenon_deps.cmake` (packages / sibling checkouts / FetchContent / vcpkg) |
| TLS & QUIC | OpenSSL 3.5.0+ |
| Database | PostgreSQL 14+ (`libpqxx` 7.9.2) & SQLite 3 |
| Container | Docker + Docker Compose |
| Orchestration | Kubernetes (HPA, StatefulSet, PDB) |
| Monitoring | Prometheus + Grafana + Zipkin/OTel W3C tracing |
| Code Style | clang-format 21 (Google-based) |
| Documentation | Doxygen 1.12.0 |

## Getting Started

### Prerequisites

- C++20 compiler (GCC 13+, Clang 16+, Apple Clang 15+, MSVC 2022+)
- CMake 3.24 or higher (Ninja recommended)
- OpenSSL 3.5.0+ (required for TLS 1.3, HTTP/2 gRPC, and native QUIC)
- SQLite 3 (included for embedded/test deployments) and PostgreSQL 14+ / `libpqxx` 7.9.2
- Docker (optional, for containerized deployment)

### Build from Source

```bash
git clone https://github.com/kcenon/common_game_server.git
cd common_game_server

# Configure and build using CMake presets
cmake --preset default
cmake --build --preset default -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)

# Run unit and integration tests
ctest --preset default --output-on-failure -LE benchmark
```

Step-by-step tutorial: [`docs/GETTING_STARTED.md`](docs/GETTING_STARTED.md) ·
Full build guide: [`docs/guides/BUILD_GUIDE.md`](docs/guides/BUILD_GUIDE.md)

### Run a Service

```bash
cmake --preset ci
cmake --build --preset ci -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)

./build-ci/src/services/auth/cgs_auth_server --config deploy/config/auth.yaml
./build-ci/src/services/gateway/cgs_gateway_server --config deploy/config/gateway.yaml
./build-ci/src/services/game/cgs_game_server --config deploy/config/game.yaml
```

### Docker Deployment

```bash
cd deploy
docker compose up --build
```

### Kubernetes Deployment

```bash
kubectl apply -f deploy/k8s/base/
```

Production deployment: [`docs/guides/DEPLOYMENT_GUIDE.md`](docs/guides/DEPLOYMENT_GUIDE.md)

## Microservices

| Service | Description | gRPC / Client Port | Health Port |
|---------|-------------|--------------------|-------------|
| GatewayServer | Client TCP/WS/QUIC/DTLS routing, rate limiting, remote gRPC forwarding | 8080 (TCP) / 8081 (WS) | 9100 |
| AuthServer | JWT HS256/RS256 authentication, SQLite/PostgreSQL stores, audit logging | 9001 (gRPC) | 9101 |
| LobbyServer | ELO matchmaking, party management, region queues | 9002 (gRPC) | 9102 |
| DBProxyServer | `connection_pool`, LRU cache, read replica routing, wire-bound SQL | 9003 (gRPC) | 9103 |
| GameServer | 20 Hz ECS world simulation, map instances, RoundRobin-balanced nodes | 9010 (gRPC) | 9110 |

## Documentation

| Category | Document |
|---|---|
| Index | [`docs/README.md`](docs/README.md) |
| Quick start | [`docs/GETTING_STARTED.md`](docs/GETTING_STARTED.md) |
| Features | [`docs/FEATURES.md`](docs/FEATURES.md) |
| Architecture | [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) |
| API reference | [`docs/API_REFERENCE.md`](docs/API_REFERENCE.md) · [Quick reference](docs/API_QUICK_REFERENCE.md) |
| Benchmarks | [`docs/BENCHMARKS.md`](docs/BENCHMARKS.md) |
| Production quality | [`docs/PRODUCTION_QUALITY.md`](docs/PRODUCTION_QUALITY.md) |
| Project structure | [`docs/PROJECT_STRUCTURE.md`](docs/PROJECT_STRUCTURE.md) |
| Roadmap | [`docs/ROADMAP.md`](docs/ROADMAP.md) |
| Changelog | [`CHANGELOG.md`](CHANGELOG.md) |
| Ecosystem | [`docs/ECOSYSTEM.md`](docs/ECOSYSTEM.md) |
| ADR records | [`docs/adr/`](docs/adr/) |

### How-to guides
[Build](docs/guides/BUILD_GUIDE.md) ·
[Deployment](docs/guides/DEPLOYMENT_GUIDE.md) ·
[Configuration](docs/guides/CONFIGURATION_GUIDE.md) ·
[Testing](docs/guides/TESTING_GUIDE.md) ·
[Plugin development](docs/guides/PLUGIN_DEVELOPMENT_GUIDE.md) ·
[Troubleshooting](docs/guides/TROUBLESHOOTING.md) ·
[FAQ](docs/guides/FAQ.md)

### Advanced topics
[ECS deep dive](docs/advanced/ECS_DEEP_DIVE.md) ·
[Foundation adapters](docs/advanced/FOUNDATION_ADAPTERS.md) ·
[Protocol specification](docs/advanced/PROTOCOL_SPECIFICATION.md) ·
[Database schema](docs/advanced/DATABASE_SCHEMA.md)

## CI/CD Pipeline

The project runs 6 automated workflows on every push and pull request:

| Workflow | Description | Trigger |
|----------|-------------|---------|
| **CI** | Lint (clang-format) → Build & Test (3 configs) | push, PR |
| **Code Coverage** | lcov coverage report | push, PR |
| **API Docs** | Doxygen documentation generation | push, PR |
| **Benchmarks** | Performance benchmark suite | manual |
| **Load Test** | CCU validation scripts | manual |
| **Chaos Tests** | Fault injection & resilience testing | manual |

CI guide: [`docs/contributing/CI_CD_GUIDE.md`](docs/contributing/CI_CD_GUIDE.md)

## Contributing

We welcome contributions! See [`CONTRIBUTING.md`](CONTRIBUTING.md) for the
development workflow, coding standards, and PR process.

- **Code of Conduct** — [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md)
- **Security policy** — [`SECURITY.md`](SECURITY.md)
- **Versioning** — [`VERSIONING.md`](VERSIONING.md)
- **Coding standards** — [`docs/contributing/CODING_STANDARDS.md`](docs/contributing/CODING_STANDARDS.md)

### Code Style

This project uses clang-format 21+ (Google-based, 4-space indent, 100-column
limit). CI enforces formatting on every PR. To check locally:

```bash
find include/cgs src -name '*.hpp' -o -name '*.cpp' | xargs clang-format --dry-run --Werror
```

### Git Blame

To skip the mass formatting commit in `git blame`:

```bash
git config blame.ignoreRevsFile .git-blame-ignore-revs
```

## License

This project is licensed under the BSD 3-Clause License — see [LICENSE](LICENSE)
for details. Third-party dependency licenses: [LICENSE-THIRD-PARTY](LICENSE-THIRD-PARTY)
and [NOTICES](NOTICES).
