# Dependency Matrix

This document tracks the version compatibility matrix between
`common_game_server` v2.0.0 and its upstream and downstream dependencies in
the kcenon ecosystem.

> **Audience**: Maintainers, integrators, and CI authors.

## Position in kcenon Ecosystem

`common_game_server` is an **application-tier framework** built on top of the
**7 stable kcenon 2.0.0 foundation systems**. It does not have any downstream
dependents in the ecosystem (no other kcenon system depends on
`common_game_server`).

```
Tier 0  common_system            (Result<T>, DI, config, circuit breaker, event bus)
Tier 1  thread_system            (typed_thread_pool, cancellation_token, token_bucket)
        container_system         (value_container MessagePack/JSON, container_schema)
Tier 2  logger_system            (async logger, json_formatter, otel_context, audit/signal)
Tier 3  monitoring_system        (performance_monitor, health_monitor, distributed_tracer)
        database_system          (connection_pool, PostgreSQL + SQLite prepared statements)
Tier 4  network_system           (Zero-Asio TCP/UDP/WS/QUIC/DTLS, http_server, gRPC/HTTP2+TLS)
──────────────────────────────────────────────────────────────────────────────────────────
App     common_game_server 2.0.0  ◀── (this project)
```

## Upstream Dependencies (7 Stable kcenon 2.0.0 Systems)

Resolved via `cmake/kcenon_deps.cmake` (installed CMake package, sibling local
checkout, vcpkg manifest mode, or pinned 2.0.0 FetchContent commit SHAs).

| Library | Version | License | Used For |
|---------|---------|---------|----------|
| common_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `Result<T>` / `VoidResult`, negative `ErrorCode` band `[-2599, -1000]`, `di::service_container`, `di::unified_bootstrapper`, `config_loader` / `config_watcher`, `cli_config_parser`, `circuit_breaker`, `simple_event_bus` |
| thread_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `typed_thread_pool`, `cancellation_token`, lock-free `token_bucket` in `GameJobScheduler` and Gateway rate limiter |
| container_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `value_container` MessagePack/JSON serialization and `container_schema` in `GameSerializer`, `SnapshotManager`, and gRPC RPC payloads |
| logger_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `logger`, `json_formatter`, `otel_context_storage`, crash-safe `signal_manager`, `audit_logger` in `AuthServer` |
| monitoring_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `performance_monitor`, `health_monitor`, `distributed_tracer`, `zipkin_exporter` with W3C `traceparent` and bounded label cardinality |
| database_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `connection_pool`, RAII `pooled_connection`, PostgreSQL + SQLite wire-bound `select_prepared` / `execute_prepared` in `GameDatabase`, `DBProxyServer`, and persistent Auth stores |
| network_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | Zero-Asio TCP/UDP/WebSocket/QUIC/DTLS facades with backpressure, `http_server` (`/healthz`, `/readyz`, `/metrics`), and persistent multiplexed `grpc_server` / `grpc_client` (HTTP/2+TLS) |

### Explicitly Excluded Modules

To keep v2.0.0 strictly on stable, production-verified dependencies, the
following upstream alpha/beta/experimental modules are **not** used:

- `messaging_system` (`2.0.0-alpha.1`)
- `file_trans_system` (`2.0.0-beta.1`)
- `database_system` experimental `USE_REDIS` and `USE_MONGODB` backends

## Downstream Consumers

`common_game_server` has **no downstream consumers** in the kcenon ecosystem.
It is an application leaf -- game studios and out-of-tree plugins consume it as
a server framework.

## Third-Party Dependencies

See [`LICENSE-THIRD-PARTY`](LICENSE-THIRD-PARTY) for the full list and
[`docs/SOUP.md`](docs/SOUP.md) for the structured Bill of Materials.

| Package | Version | Source |
|---------|---------|--------|
| OpenSSL | 3.5.0+ | System / Homebrew / `/opt/cgs-deps` (required for native QUIC & TLS 1.3) |
| yaml-cpp | 0.8.0 | System / vcpkg / FetchContent |
| libpqxx | 7.9.2 | System / `/opt/cgs-deps` (C++20 PostgreSQL backend) |
| SQLite | 3.x | System / vcpkg (built-in SQLite backend) |
| googletest | 1.15.2 | System / vcpkg / FetchContent (unit, integration, and benchmark suites) |

## Compatibility Notes

### C++ Standard

`common_game_server` v2.0.0 requires **C++20**. Minimum tested compilers:

- GCC 13+ (Ubuntu 24.04 CI)
- Clang 16+
- Apple Clang 15+ (macOS 15 CI)
- MSVC 2022+ (19.30+)

### Platform Support

| Platform | Support Level |
|----------|---------------|
| Linux (Ubuntu 24.04 x86_64) | First-class (CI tested: Debug + Release + Coverage) |
| macOS 15+ (Apple Silicon) | First-class (CI tested: Release) |
| Windows (MSVC 2022+) | Best-effort (no CI yet) |

### CMake

Minimum CMake version: **3.24** (Conan 2 has been removed in v2.0.0).

Standard presets via [`CMakePresets.json`](CMakePresets.json):
`default`, `debug`, `release`, `asan`, `tsan`, `ci`.

## Version Update Policy

When upgrading any kcenon dependency:

1. Update pinned commits/versions in `cmake/kcenon_deps.cmake` and `.github/actions/checkout-kcenon-deps`
2. Update this matrix table, [`LICENSE-THIRD-PARTY`](LICENSE-THIRD-PARTY), [`NOTICES`](NOTICES), and [`docs/SOUP.md`](docs/SOUP.md)
3. Add an entry to [`CHANGELOG.md`](CHANGELOG.md)
4. Run the full CI matrix to confirm zero regressions
5. Evaluate SemVer impact per [`VERSIONING.md`](VERSIONING.md)

---

*Last updated: 2026-12-28 -- synced with kcenon ecosystem 2.0.0 release*
