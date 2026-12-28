# 아키텍처

> [English](ARCHITECTURE.md) · **한국어**

본 문서는 `common_game_server`의 고수준 아키텍처를 설명합니다. 특정 서브시스템의
내부 세부 사항은 [`advanced/`](advanced/) 디렉토리를 참조하세요.

## 계층 모델

`common_game_server`는 6개 계층으로 구성되며, 엄격한 하향식 의존 흐름을 갖습니다.
상위 계층은 하위 계층에 의존할 수 있지만, 그 반대는 결코 없습니다.

```
+-------------------------------------------------------------------+
|  Layer 6: 플러그인 계층                                             |
|  ----------------------------------------------------------------- |
|  MMORPG / 배틀로얄 / RTS / 커스텀 플러그인                          |
|  핫 리로드 (개발), 의존성 해결, 이벤트 통신                         |
+-------------------------------------------------------------------+
|  Layer 5: 게임 로직 계층                                            |
|  ----------------------------------------------------------------- |
|  Object · Combat · World · AI (BehaviorTree) · Quest · Inventory   |
+-------------------------------------------------------------------+
|  Layer 4: 코어 ECS 계층                                             |
|  ----------------------------------------------------------------- |
|  EntityManager · ComponentPool (SparseSet) · SystemScheduler (DAG) |
|  Query (컴파일 타임 concepts) · 병렬 실행                           |
+-------------------------------------------------------------------+
|  Layer 3: 서비스 계층                                               |
|  ----------------------------------------------------------------- |
|  AuthServer · GatewayServer · GameServer · LobbyServer · DBProxy   |
|  HTTP/2+TLS gRPC 메시, GatewayNetworkRuntime, cgs_service_runner   |
+-------------------------------------------------------------------+
|  Layer 2: FOUNDATION 어댑터 계층                                   |
|  ----------------------------------------------------------------- |
|  GameLogger · GameNetworkManager · GameDatabase · GameJobScheduler |
|  GameMetrics · GameSerializer · ConfigManager · ServiceLocator     |
|  GameResult<T> (kcenon::common::Result<T>), ErrorCode [-2599..-1000]|
+-------------------------------------------------------------------+
|  Layer 1: 7개의 안정화된 KCENON 2.0.0 FOUNDATION 시스템             |
|  ----------------------------------------------------------------- |
|  common_system (Tier 0) · thread_system · container_system         |
|  logger_system · monitoring_system · database_system (PG + SQLite) |
|  network_system (Zero-Asio, OpenSSL 3.5+)                          |
+-------------------------------------------------------------------+
```

## 계층별 책임

### Layer 1 — 7개의 안정화된 kcenon 2.0.0 Foundation 시스템

`cmake/kcenon_deps.cmake`(설치된 패키지, 로컬 형제 체크아웃, vcpkg 또는 고정된
2.0.0 FetchContent SHA)를 통해 해결되는 외부 의존성입니다. 알파/베타/실험 모듈
(`messaging_system`, `file_trans_system`, Redis, MongoDB)은 엄격히 제외됩니다.
[`../DEPENDENCY_MATRIX.md`](../DEPENDENCY_MATRIX.md) 참조.

**핵심 원칙**: `common_game_server`는 foundation 시스템을 수정하거나 fork하지
않습니다. 모든 생태계 개선 사항은 해당 저장소로 upstream 합니다.

### Layer 2 — Foundation 어댑터 계층

kcenon 2.0.0 API를 게임 서버 친화적 퍼사드로 감싸는 얇은 PIMPL 래퍼 계층으로,
공개 헤더에 네트워크/OpenSSL 헤더가 노출되지 않도록 격리합니다.

**왜 래퍼 계층이 필요한가?**
1. 게임 도메인 특화 퍼사드 (`GameLogger`, `GameNetworkManager`, `GameDatabase`, `GameMetrics`, `GameSerializer`)
2. 일관된 오류 모델 (`cgs::foundation::GameResult<T>` = `kcenon::common::Result<T>`, 음수 `ErrorCode` 대역 `[-2599, -1000]`)
3. 6바이트 `[4B length][2B opcode]` 와이어 프레이밍 및 백프레셔 제어
4. 상위 ABI/헤더 변경으로부터의 절연

헤더: [`include/cgs/foundation/`](../include/cgs/foundation/)
구현: [`src/foundation/`](../src/foundation/)
상세: [`advanced/FOUNDATION_ADAPTERS.md`](advanced/FOUNDATION_ADAPTERS.md)

### Layer 3 — 서비스 계층

영구 멀티플렉싱 **HTTP/2+TLS gRPC 메시**(`ServiceRpcServer`/`ServiceRpcClient`)로
통신하는 5개의 독립형 마이크로서비스:

| 서비스 | gRPC / 클라이언트 포트 | 헬스 포트 | 역할 |
|--------|------------------------|-----------|------|
| GatewayServer | TCP `8080`, WS `8081` (QUIC/DTLS 선택) | `9100` | 클라이언트 라우팅, 속도 제한, `GatewayNetworkRuntime` 기반 원격 gRPC 위임 |
| AuthServer | gRPC `9001` | `9101` | JWT HS256/RS256 인증, SQLite/PostgreSQL 영속 저장소, 감사 로깅 |
| LobbyServer | gRPC `9002` | `9102` | ELO 매치메이킹, 파티 관리, 지역 큐 |
| DBProxyServer | gRPC `9003` | `9103` | `database_system` 커넥션 풀, LRU 캐시, 읽기 복제본, 와이어 바인딩 SQL |
| GameServer | gRPC `9010` | `9110` | 20 Hz ECS 월드 시뮬레이션, 맵 인스턴스, RoundRobin 분산 노드 |

모든 서비스는 `cgs_service_runner`([`src/services/runner/`](../src/services/runner/))를
공유하며, 다음을 처리합니다:
- YAML 설정 로딩 (`kcenon::common::config`)
- 시그널 처리 (SIGINT, SIGTERM) 및 LIFO 우아한 종료 훅
- HTTP 헬스/레디니스/메트릭 엔드포인트 (`/healthz`, `/readyz`, `/metrics`, `kcenon::network::core::http_server`)
- 공용 서비스 간 HTTP/2+TLS gRPC 전송 (`ServiceRpcServer`/`ServiceRpcClient`, W3C `traceparent` 전파)
- WAL + MessagePack 스냅샷 (`PersistenceManager`)

구현: [`src/services/`](../src/services/)
상세: [`adr/ADR-004-microservice-decomposition.md`](adr/ADR-004-microservice-decomposition.md)

### Layer 4 — 코어 ECS 계층

데이터 지향 Entity-Component System.

**핵심 타입**:
- `EntityManager` — 엔티티 생성/소멸, 버전 재활용
- `ComponentPool<T>` — 컴포넌트 타입 T를 위한 sparse-set 저장소
- `SystemScheduler` — 병렬 실행을 갖는 DAG 기반 시스템 순서 결정
- `Query<Components...>` — 컴파일 타임 검증 컴포넌트 반복

**성능 특성**:
- 캐시 친화적 SoA 컴포넌트 레이아웃
- O(1) 엔티티 조회, O(1) 컴포넌트 추가/제거
- 10,000 엔티티를 5 ms 미만에 처리 (단일 틱)

헤더: [`include/cgs/ecs/`](../include/cgs/ecs/)
구현: [`src/ecs/`](../src/ecs/)
상세: [`advanced/ECS_DEEP_DIVE.md`](advanced/ECS_DEEP_DIVE.md) ·
[`adr/ADR-002-entity-component-system.md`](adr/ADR-002-entity-component-system.md)

### Layer 5 — 게임 로직 계층

표준적인 게임 서버 기능을 구현하는 구체적 ECS 시스템:

| 시스템 | 컴포넌트 | 목적 |
|--------|---------|------|
| ObjectSystem | Position, Velocity, Rotation | 엔티티 변환 |
| CombatSystem | Health, Attack, Defense | 데미지 해결 |
| WorldSystem | MapInstance, Region | 월드 상태 및 영역 |
| AISystem | BehaviorTree, AIState | NPC 의사 결정 |
| QuestSystem | QuestProgress, QuestObjective | 퀘스트 추적 |
| InventorySystem | Inventory, ItemSlot | 플레이어 인벤토리 |

이는 레퍼런스 구현입니다 — 플러그인이 이를 대체하거나 확장할 수 있습니다.

헤더: [`include/cgs/game/`](../include/cgs/game/)
구현: [`src/game/`](../src/game/)

### Layer 6 — 플러그인 계층

사용자가 작성한 게임 로직, 동적으로 로드됨.

**라이프사이클**:
1. `PluginManager::load(path)` — 공유 라이브러리 열기, `cgs_create_plugin()` 호출
2. `GamePlugin::on_load(ctx)` — 플러그인 초기화
3. `GamePlugin::on_tick(dt)` — 매 월드 틱(50 ms)마다 호출
4. `GamePlugin::on_unload()` — 공유 라이브러리 종료 전 정리

**핫 리로드** (`CGS_HOT_RELOAD=ON`, 개발 전용):
- 파일 워처가 `plugins/` 디렉토리 모니터링
- 변경 시: 이전 버전을 우아하게 unload, 새 버전 로드
- 플러그인이 정의한 `serialize`/`deserialize` 훅을 통한 상태 마이그레이션

**샘플 플러그인**: `src/plugins/mmorpg/` — 완전한 MMORPG 게임 루프 레퍼런스.

헤더: [`include/cgs/plugin/`](../include/cgs/plugin/)
구현: [`src/plugins/`](../src/plugins/)
상세: [`adr/ADR-003-plugin-hot-reload.md`](adr/ADR-003-plugin-hot-reload.md)

## 횡단 관심사

### 오류 처리

모든 실패 가능한 작업은 `cgs::foundation::GameResult<T>`(`kcenon::common::Result<T>`
별칭)를 반환합니다. 계층 경계를 넘는 예외는 금지되며, 오류는 `cgs_error_category`에
연결된 음수 `ErrorCode`(`[-2599, -1000]`)로 표현되고 gRPC `cgs-error-code`
트레일러를 통해 서비스 경계 너머까지 정확히 보존됩니다.

### 로깅 및 분산 추적

모든 로깅은 `GameLogger`(`kcenon::logger::logger` + `json_formatter` +
`otel_context_storage` + `signal_manager`)를 통해 처리됩니다. W3C `traceparent`
헤더는 `ServiceRpcClient`에서 `ServiceRpcServer`로 자동 전파되어 `GameMetrics`
(`distributed_tracer` + `zipkin_exporter`) 및 `CorrelationScope`에 기록됩니다.

### 메트릭 및 헬스 프로브

각 서비스는 `HealthServer`(`kcenon::network::core::http_server`)를 통해 포트
`9100..9110`에서 `/healthz`, `/readyz`, Prometheus `/metrics`를 노출하며, RPC
포트에서 표준 gRPC 헬스 체크(`grpc.health.v1.Health/Check`)를 제공합니다.

### 설정

각 서비스는 YAML 설정 파일(`deploy/config/*.yaml` 또는 Kubernetes ConfigMap)을
로드하며, `kcenon::common::config::config_watcher` 기반 핫 리로드를 지원합니다.

## 배포 토폴로지

```
                    ┌─────────────────┐
                    │  게임 클라이언트│
                    └────────┬────────┘
                             │ TLS 1.3
                    ┌────────▼────────┐
                    │ GatewayServer   │ (n 복제본, HPA)
                    └────────┬────────┘
                             │
                    ┌────────┼────────────────┬────────┐
                    │        │                │        │
            ┌───────▼───┐ ┌──▼────┐ ┌───▼──┐ ┌──▼─────┐
            │ AuthServer│ │ Game  │ │ Lobby│ │DBProxy │
            │           │ │Server │ │Server│ │        │
            └───────────┘ └───┬───┘ └──────┘ └────┬───┘
                              │                    │
                              │              ┌─────▼─────┐
                              │              │PostgreSQL │
                              │              └───────────┘
                              │
                       ┌──────▼──────┐
                       │  플러그인   │
                       │ (MMORPG,    │
                       │  커스텀)    │
                       └─────────────┘
```

각 서비스는 Kubernetes HPA를 통해 수평 확장 가능합니다. DBProxy는 연결 친화성을
유지하기 위해 StatefulSet을 사용합니다. PDB는 롤링 업데이트 중 가용성을 보장합니다.

매니페스트: [`deploy/k8s/`](../deploy/k8s/)
프로덕션 가이드: [`guides/DEPLOYMENT_GUIDE.md`](guides/DEPLOYMENT_GUIDE.md)

## 설계 원칙

1. **계층 분리** — 엄격한 하향식 의존성, 상향 호출 없음
2. **Result<T, E> 전역 사용** — 계층 경계를 넘는 예외 없음
3. **어댑터 패턴** — 서드파티 API를 프로젝트 소유 인터페이스로 래핑
4. **데이터 지향 설계** — SoA 컴포넌트 레이아웃, 캐시 친화적 반복
5. **상속보다 합성** — ECS 컴포넌트, OOP 계층 구조 아님
6. **플러그인 우선** — 게임 특화 로직은 프레임워크가 아닌 플러그인에 위치
7. **기본 관측 가능** — 로깅, 메트릭, 트레이싱이 모든 계층에 내장
8. **기본 클라우드 네이티브** — Kubernetes 매니페스트가 일등 시민

## 참조

- [`FEATURES.kr.md`](FEATURES.kr.md) — 각 계층이 제공하는 것
- [`API_REFERENCE.kr.md`](API_REFERENCE.kr.md) — 계층별 공개 API
- [`PROJECT_STRUCTURE.kr.md`](PROJECT_STRUCTURE.kr.md) — 디렉토리 레이아웃
- [`adr/`](adr/) — 아키텍처 결정과 근거
- [`advanced/`](advanced/) — 특정 서브시스템 심층 분석
