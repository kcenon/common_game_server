# API Reference

> **English** · [한국어](API_REFERENCE.kr.md)

This document provides a comprehensive reference for the public API of
`common_game_server`. For a 1-page cheat sheet, see [`API_QUICK_REFERENCE.md`](API_QUICK_REFERENCE.md).
For auto-generated, code-driven docs, see the Doxygen output.

> **Stability**: v2.0.0 (SemVer 2.0.0; built on kcenon 2.0.0).
> See [`../VERSIONING.md`](../VERSIONING.md).

## Namespaces

| Namespace | Purpose | Header |
|-----------|---------|--------|
| `cgs::foundation` | `GameResult<T>`, negative `ErrorCode`, 7 kcenon 2.0.0 adapters | `<cgs/foundation/...>` |
| `cgs::ecs` | Entity-Component System (`EntityManager`, `ComponentStorage`, `SystemScheduler`, `Query`) | `<cgs/ecs/...>` |
| `cgs::game` | Game logic systems (Object, Combat, World, AI, Quest, Inventory) | `<cgs/game/...>` |
| `cgs::plugin` | `IPlugin`, `PluginManager`, `EventBus`, hot reload | `<cgs/plugin/...>` |
| `cgs::service` | Microservices, `ServiceRpcServer`/`ServiceRpcClient`, `GatewayNetworkRuntime`, `HealthServer` | `<cgs/service/...>` |

## `cgs::foundation` Error Model

### `GameResult<T>` & `ErrorCode`

`GameResult<T>` is a direct alias for `kcenon::common::Result<T>` (and
`GameResult<void>` aliases `kcenon::common::VoidResult`). All CGS errors use
categorized negative 100-code blocks in `[-2599, -1000]` backed by
`cgs_error_category` (`include/cgs/foundation/error_code.hpp`).

```cpp
using cgs::foundation::ErrorCode;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;

GameResult<int> parsePort(int value) {
    if (value <= 0 || value > 65535) {
        return GameResult<int>::err(makeError(ErrorCode::InvalidArgument, "port out of range"));
    }
    return GameResult<int>::ok(value);
}
```

### Key Foundation Facades

- **`GameLogger`** (`<cgs/foundation/game_logger.hpp>`): `kcenon::logger::logger`, `json_formatter`, `CorrelationScope` (`otel_context_storage`), crash-safe `signal_manager`.
- **`GameNetworkManager`** (`<cgs/foundation/game_network_manager.hpp>`): `Protocol::{TCP, UDP, WebSocket, QUIC, DTLS}`, `listen()`, `boundPort()`, `send()`, `broadcast()`, `setDefaultHandler()`, `setMaxPendingOutboundMessages()`, `flushPendingOutbound()`, 6-byte `NetworkMessage` framing.
- **`GameDatabase`** (`<cgs/foundation/game_database.hpp>`): `DatabaseType::{PostgreSQL, SQLite}`, `connection_pool`, `PreparedStatement::compile(DatabaseType)` (`$1..$N` / `?`), RAII `Transaction`.
- **`GameJobScheduler`** (`<cgs/foundation/game_job_scheduler.hpp>`): `typed_thread_pool`, `cancellation_token`, non-blocking DAG continuations.
- **`GameMetrics`** (`<cgs/foundation/game_metrics.hpp>`): `performance_monitor`, `health_monitor`, `distributed_tracer` (`startSpan`, `startSpanFromTraceparent`, `endSpan`), `zipkin_exporter`, Prometheus `scrape()`.
- **`GameSerializer`** (`<cgs/foundation/game_serializer.hpp>`): `value_container` MessagePack/JSON serialization, `container_schema`, `CGS_SERIALIZABLE`.
- **`ServiceRpcServer` / `ServiceRpcClient`** (`<cgs/service/service_rpc.hpp>`): HTTP/2+TLS gRPC transport, health/reflection, `RoundRobin`/`PickFirst` LB, W3C `traceparent`, and exact CGS `ErrorCode` trailer restoration.

## `cgs::ecs`

### `EntityManager`

```cpp
class EntityManager {
public:
    entity_id create();
    void destroy(entity_id e);
    bool valid(entity_id e) const;

    template<typename Component, typename... Args>
    Component& add(entity_id e, Args&&... args);

    template<typename Component>
    void remove(entity_id e);

    template<typename Component>
    Component* try_get(entity_id e);

    template<typename... Components>
    Query<Components...> query();
};
```

### `Query<Components...>`

```cpp
template<typename... Components>
class Query {
public:
    template<typename F> void each(F&& f);
    template<typename F> void par_each(F&& f);
    size_t count() const;
};
```

### `SystemScheduler`

```cpp
class SystemScheduler {
public:
    template<typename System, typename... Args>
    SystemHandle add(Args&&... args);

    template<typename System>
    SystemHandle add_after(/* ... */);

    void tick(EntityManager& em, float dt);
};
```

## `cgs::plugin`

### `GamePlugin`

```cpp
class GamePlugin {
public:
    virtual ~GamePlugin() = default;
    virtual std::string_view name() const = 0;
    virtual std::string_view version() const = 0;
    virtual std::vector<std::string> dependencies() const { return {}; }

    virtual Result<void> on_load(PluginContext& ctx) = 0;
    virtual Result<void> on_tick(float dt) = 0;
    virtual Result<void> on_unload() = 0;
};

// Required entry point in every plugin shared library
extern "C" GamePlugin* cgs_create_plugin();
```

### `PluginManager`

```cpp
class PluginManager {
public:
    explicit PluginManager(GameFoundation& foundation);

    Result<plugin_handle> load(std::string_view path);
    Result<void> unload(plugin_handle h);
    Result<void> tick_all(float dt);
    std::vector<plugin_info> list() const;
};
```

## `cgs::service`

Each service exposes a configuration struct and a server class:

```cpp
struct AuthServerConfig { /* ... */ };
class AuthServer { /* ... */ };

struct GatewayServerConfig { /* ... */ };
class GatewayServer { /* ... */ };

struct GameServerConfig { /* ... */ };
class GameServer { /* ... */ };

struct LobbyServerConfig { /* ... */ };
class LobbyServer { /* ... */ };

struct DBProxyConfig { /* ... */ };
class DBProxy { /* ... */ };
```

All services follow the same lifecycle pattern:

```cpp
SomeServiceConfig cfg = SomeServiceConfig::from_yaml("config/service.yaml");
SomeService server(cfg, foundation);
auto r = server.start();          // returns Result<void>
// ... runs until stop() is called or signal received
server.stop();
```

## Versioning

Compile-time version macros are available in `<cgs/version.hpp>`:

```cpp
#define CGS_VERSION_MAJOR 0
#define CGS_VERSION_MINOR 1
#define CGS_VERSION_PATCH 0
#define CGS_VERSION_STRING "0.1.0"
```

Runtime version query:

```cpp
namespace cgs {
    constexpr std::string_view version() noexcept;
}
```

## See Also

- [`API_QUICK_REFERENCE.md`](API_QUICK_REFERENCE.md) — 1-page cheat sheet
- [`ARCHITECTURE.md`](ARCHITECTURE.md) — How these APIs fit together
- [`advanced/`](advanced/) — Internal details, performance notes
- Doxygen output — Auto-generated, code-driven reference (run `doxygen Doxyfile`)
