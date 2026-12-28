# API 레퍼런스

> [English](API_REFERENCE.md) · **한국어**

본 문서는 `common_game_server`의 공개 API에 대한 종합 레퍼런스를 제공합니다.
1페이지 치트시트는 [`API_QUICK_REFERENCE.md`](API_QUICK_REFERENCE.md)를,
자동 생성되는 코드 기반 문서는 Doxygen 출력을 참조하세요.

> **안정성**: v2.0.0 (SemVer 2.0.0; kcenon 2.0.0 기반).
> [`../VERSIONING.md`](../VERSIONING.md) 참조.

## 네임스페이스

| 네임스페이스 | 목적 | 헤더 |
|------------|------|------|
| `cgs::foundation` | `GameResult<T>`, 음수 `ErrorCode`, 7개 kcenon 2.0.0 어댑터 | `<cgs/foundation/...>` |
| `cgs::ecs` | Entity-Component System (`EntityManager`, `ComponentStorage`, `SystemScheduler`, `Query`) | `<cgs/ecs/...>` |
| `cgs::game` | 게임 로직 시스템 (Object, Combat, World, AI, Quest, Inventory) | `<cgs/game/...>` |
| `cgs::plugin` | `IPlugin`, `PluginManager`, `EventBus`, 핫 리로드 | `<cgs/plugin/...>` |
| `cgs::service` | 마이크로서비스, `ServiceRpcServer`/`ServiceRpcClient`, `GatewayNetworkRuntime`, `HealthServer` | `<cgs/service/...>` |

## `cgs::foundation::GameResult<T>` 및 `ErrorCode`

`GameResult<T>`는 `kcenon::common::Result<T>`의 직접 별칭이며, 모든 CGS 오류는
`cgs_error_category`에 연결된 음수 100-코드 블록(`[-2599, -1000]`)을 사용합니다.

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

전체 API 표면은 영문 [`API_REFERENCE.md`](API_REFERENCE.md)와 동일합니다.
번역 노력 절약을 위해 본 문서는 핵심 타입과 사용 예시만 한국어로 제공하고,
시그니처 자체는 영문판을 정본으로 합니다.

## `cgs::foundation` 및 `cgs::service` 핵심 퍼사드

```cpp
// 네트워크 매니저 (TCP/UDP/WebSocket/QUIC/DTLS + 백프레셔)
cgs::foundation::GameNetworkManager net;
auto res = net.listen(8080, cgs::foundation::Protocol::TCP);

// 데이터베이스 (PostgreSQL + SQLite 커넥션 풀 및 와이어 바인딩 준비된 명령문)
cgs::foundation::GameDatabase db;
cgs::foundation::DatabaseConfig dbCfg;
dbCfg.connectionString = ":memory:";
dbCfg.dbType = cgs::foundation::DatabaseType::SQLite;
(void)db.connect(dbCfg);

// 서비스 간 gRPC/HTTP2+TLS 클라이언트/서버
cgs::service::ServiceRpcServer rpcServer;
```

## `cgs::ecs` 사용 예시

```cpp
EntityManager em;
auto e = em.create();
em.add<Position>(e, {10.0f, 20.0f});
em.add<Velocity>(e, {1.0f, 0.0f});

em.query<Position, Velocity>().each([](auto& p, const auto& v) {
    p.x += v.dx;
    p.y += v.dy;
});

SystemScheduler sched;
sched.add<MovementSystem>();
sched.tick(em, 0.05f);  // 50 ms (20 Hz)
```

## `cgs::plugin` 사용 예시

```cpp
class MyPlugin : public GamePlugin {
public:
    Result<void> on_load(PluginContext& ctx) override { return {}; }
    Result<void> on_tick(float dt) override { return {}; }
    Result<void> on_unload() override { return {}; }
};

extern "C" GamePlugin* cgs_create_plugin() { return new MyPlugin(); }
```

## 버전 정보

```cpp
#include <cgs/version.hpp>

#if CGS_VERSION_MAJOR >= 2
    // v2.0.0+ kcenon 2.0.0 ecosystem API
#endif
```

## 참조

- [`API_QUICK_REFERENCE.md`](API_QUICK_REFERENCE.md) — 1페이지 치트시트
- [`API_REFERENCE.md`](API_REFERENCE.md) — 영문 정본 (모든 시그니처 포함)
- [`ARCHITECTURE.kr.md`](ARCHITECTURE.kr.md) — 이러한 API가 어떻게 결합되는지
- Doxygen 출력 — 자동 생성, 코드 기반 레퍼런스 (`doxygen Doxyfile` 실행)
