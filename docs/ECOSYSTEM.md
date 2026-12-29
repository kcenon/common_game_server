# Ecosystem Integration

## Position in kcenon Ecosystem

**common_game_server** v2.0.0 is an **application-tier framework** built on top
of the **7 stable kcenon 2.0.0 foundation systems**. It delegates generic
control/infrastructure concerns (error handling, DI, configuration, logging,
metrics/tracing, database pooling, and Zero-Asio networking/gRPC) to kcenon
2.0.0 while keeping its 20 Hz real-time ECS hot path, compact 6-byte game wire
framing, and `IPlugin` boundary in-house.

```
Tier 0   common_system          ◀── Result<T>, DI, config, circuit breaker, event bus
            │
Tier 1   thread_system          container_system
            │                       │
Tier 2   logger_system              │
            │                       │
Tier 3   monitoring_system      database_system (PostgreSQL + SQLite)
            │                       │
Tier 4   network_system (Zero-Asio TCP/UDP/WS/QUIC/DTLS, HTTP, gRPC/HTTP2+TLS)
            │
App      common_game_server 2.0.0  ◀── this project
```

`common_game_server` is an **application leaf** -- no other kcenon system
depends on it. Alpha/beta/experimental modules (`messaging_system`,
`file_trans_system`, Redis, MongoDB) are intentionally excluded.

## Dependencies (7 Stable kcenon 2.0.0 Systems)

| System | Version | License | How It Is Used |
|--------|---------|---------|----------------|
| common_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `Result<T>`/`VoidResult`, negative `ErrorCode` category, `di::service_container`, `config_loader`/`config_watcher`, `cli_config_parser`, `circuit_breaker`, `simple_event_bus` |
| thread_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `typed_thread_pool`, `cancellation_token`, lock-free `token_bucket` |
| container_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `value_container` MessagePack/JSON serialization, `container_schema` |
| logger_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `logger`, `json_formatter`, `otel_context_storage`, crash-safe `signal_manager`, `audit_logger` |
| monitoring_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `performance_monitor`, `health_monitor`, `distributed_tracer`, `zipkin_exporter` |
| database_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | `connection_pool`, PostgreSQL + SQLite wire-bound `select_prepared`/`execute_prepared` |
| network_system | 2.0.0 | Apache-2.0 WITH LLVM-exception | Zero-Asio TCP/UDP/WebSocket/QUIC/DTLS, `http_server`, HTTP/2+TLS `grpc_server`/`grpc_client` |

Pinned versions and commits: see [`../DEPENDENCY_MATRIX.md`](../DEPENDENCY_MATRIX.md).

## Dependent Systems

| System | Relationship |
|--------|-------------|
| (none) | `common_game_server` is an application leaf -- no kcenon system depends on it |

## Compatibility Matrix

| common_game_server | common_system | thread_system | container_system | logger_system | monitoring_system | database_system | network_system |
|---|---|---|---|---|---|---|---|
| 2.0.0 (current) | 2.0.0 | 2.0.0 | 2.0.0 | 2.0.0 | 2.0.0 | 2.0.0 | 2.0.0 |

See [`../DEPENDENCY_MATRIX.md`](../DEPENDENCY_MATRIX.md) for the maintained version table.
