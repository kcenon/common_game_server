# API Quick Reference

A 1-page cheat sheet of the most-used `cgs::*` v2.0.0 types and functions. For
full details, see [`API_REFERENCE.md`](API_REFERENCE.md).

## Headers

```cpp
#include <cgs/cgs.hpp>                              // Umbrella header
#include <cgs/version.hpp>                          // CGS_VERSION_MAJOR == 2

// Individual modules:
#include <cgs/foundation/game_result.hpp>           // GameResult<T> (= kcenon::common::Result<T>)
#include <cgs/foundation/error_code.hpp>            // Negative ErrorCode [-2599, -1000]
#include <cgs/foundation/game_logger.hpp>           // GameLogger, CorrelationScope
#include <cgs/foundation/game_network_manager.hpp>  // TCP/UDP/WebSocket/QUIC/DTLS + backpressure
#include <cgs/foundation/game_database.hpp>         // PostgreSQL + SQLite connection_pool
#include <cgs/foundation/game_metrics.hpp>          // Metrics, health, W3C distributed tracing
#include <cgs/foundation/game_serializer.hpp>       // value_container MessagePack/JSON
#include <cgs/ecs/entity_manager.hpp>
#include <cgs/ecs/system_scheduler.hpp>
#include <cgs/plugin/iplugin.hpp>
#include <cgs/service/service_rpc.hpp>              // ServiceRpcServer / ServiceRpcClient (gRPC)
#include <cgs/service/gateway_network_runtime.hpp>  // Client listeners -> Gateway -> gRPC
```

## Result and Error Handling

```cpp
using cgs::foundation::ErrorCode;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;

GameResult<int> divide(int a, int b) {
    if (b == 0) {
        return GameResult<int>::err(makeError(ErrorCode::InvalidArgument, "division by zero"));
    }
    return GameResult<int>::ok(a / b);
}

auto r = divide(10, 2);
if (r.is_ok()) {
    int val = r.value();
} else {
    auto code = cgs::foundation::errorCode(r.error());
}
```

## Foundation Adapters

```cpp
using namespace cgs::foundation;

GameLogger::instance().log(LogLevel::Info, LogCategory::Core, "server started");

GameNetworkManager net;
(void)net.listen(8080, Protocol::TCP);

GameDatabase db;
DatabaseConfig dbCfg;
dbCfg.connectionString = ":memory:";
dbCfg.dbType = DatabaseType::SQLite;
(void)db.connect(dbCfg);

auto stmt = db.prepare("SELECT id, name FROM players WHERE id = $id");
stmt.value().bindInt("id", 42);
auto rows = db.query(stmt.value());

GameMetrics::instance().incrementCounter("cgs_requests_total");
```

## Inter-Service gRPC Mesh & Tracing

```cpp
using namespace cgs::service;

ServiceRpcServerConfig srvCfg;
srvCfg.port = 9001;
AuthGrpcServer authRpc(authServer, srvCfg);
(void)authRpc.start();

ServiceRpcClientConfig cliCfg;
cliCfg.endpoints.push_back({"127.0.0.1", authRpc.boundPort()});
cliCfg.tls.caPath = authRpc.activeCertPath();
AuthGrpcClient authClient(cliCfg);
(void)authClient.connect();
```

## Build Macros

```cpp
#if CGS_VERSION_MAJOR >= 2
    // v2.0.0+ kcenon 2.0.0 API
#endif

#if defined(CGS_HOT_RELOAD)
    // Plugin hot reload enabled (development only)
#endif
```

## See Also

- Full API: [`API_REFERENCE.md`](API_REFERENCE.md)
- Architecture: [`ARCHITECTURE.md`](ARCHITECTURE.md)
- Getting started: [`GETTING_STARTED.md`](GETTING_STARTED.md)
- Benchmarks: [`BENCHMARKS.md`](BENCHMARKS.md)
