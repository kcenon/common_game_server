# 기능

> [English](FEATURES.md) · **한국어**

`common_game_server`의 전체 기능 매트릭스입니다. 아키텍처는 [`ARCHITECTURE.kr.md`](ARCHITECTURE.kr.md),
성능 수치는 [`BENCHMARKS.kr.md`](BENCHMARKS.kr.md)를 참조하세요.

## 기능 개요

| 카테고리 | 기능 | 상태 |
|---|---|---|
| **Foundation** | 7개의 안정화된 kcenon 2.0.0 어댑터 | Stable |
| | `GameResult<T>` (`kcenon::common::Result<T>`) + 음수 `ErrorCode` | Stable |
| | DI 컨테이너 (`di::service_container`), 설정 워처, 이벤트 버스 | Stable |
| | 구조화된 JSON 로깅, OTel 상관 ID, 감사 및 크래시 안전 플러시 | Stable |
| | Zero-Asio TCP/UDP/WebSocket/QUIC/DTLS + 바운드 백프레셔 큐 | Stable |
| | PostgreSQL + SQLite `connection_pool` 및 와이어 바인딩 `PreparedStatement::compile` | Stable |
| **ECS** | sparse-set 저장소를 사용하는 엔티티 매니저 | Stable |
| | SoA 레이아웃의 컴포넌트 풀 | Stable |
| | DAG 의존성을 갖는 시스템 스케줄러 | Stable |
| | 병렬 시스템 실행 | Stable |
| | 컴파일 타임 컴포넌트 쿼리 | Stable |
| **플러그인** | 플러그인 라이프사이클 인터페이스 (`load`/`tick`/`unload`) | Stable |
| | 핫 리로드 (개발용) | Beta |
| | 플러그인 간 의존성 해결 | Stable |
| | 이벤트 버스를 통한 플러그인 통신 | Stable |
| | MMORPG 샘플 플러그인 | Reference |
| **마이크로서비스** | AuthServer (JWT HS256/RS256, SQLite/PostgreSQL, gRPC `9001`) | Stable |
| | GatewayServer + `GatewayNetworkRuntime` (TCP/WS/QUIC/DTLS, 원격 gRPC) | Stable |
| | GameServer (20 Hz ECS 월드 시뮬레이션, gRPC `9010`, RoundRobin LB) | Stable |
| | LobbyServer (ELO 매치메이킹, 파티, gRPC `9002`) | Stable |
| | DBProxyServer (`connection_pool`, LRU 캐시, 읽기 복제본, gRPC `9003`) | Stable |
| **게임 로직** | Object 시스템 | Stable |
| | Combat 시스템 | Stable |
| | World 시스템 | Stable |
| | AI (BehaviorTree) | Stable |
| | Quest 시스템 | Stable |
| | Inventory 시스템 | Stable |
| **보안** | JWT RS256 서명 및 검증 | Stable |
| | TLS 1.3 종단 처리 | Stable |
| | Token bucket 속도 제한 | Stable |
| | SQL 매개변수화 (문자열 연결 금지) | Stable |
| | 경계에서의 입력 검증 | Stable |
| **신뢰성** | Write-Ahead Log (WAL) + 스냅샷 | Stable |
| | 회로 차단기 패턴 | Stable |
| | 우아한 종료 | Stable |
| | 카오스 테스트 하네스 | Stable |
| **클라우드 네이티브** | 서비스별 Dockerfile | Stable |
| | Kubernetes 매니페스트 (Deployment, Service, HPA, PDB, StatefulSet) | Stable |
| | Prometheus 메트릭 엔드포인트 | Stable |
| | Grafana 대시보드 | Stable |
| | Health 및 readiness probe | Stable |
| **관측성** | 구조화된 로깅 (JSON + OTel 컨텍스트) | Stable |
| | 상관 ID 및 gRPC 구간 W3C `traceparent` 전파 | Stable |
| | 메트릭: counters, gauges, histograms (라벨 카디널리티 제한) | Stable |
| | 분산 트레이싱 (`distributed_tracer` + `zipkin_exporter`) | Stable |
| **문서화** | Doxygen API 문서 | Stable |
| | 이중 언어 (영어 / 한국어) 핵심 문서 | Stable |
| | ADR 기록 | Stable |
| | 아키텍처 다이어그램 | Stable |

**상태 범례**:
- **Stable** — 프로덕션 준비됨, MINOR 버전 내에서 API 안정
- **Beta** — 동작하지만 다음 MINOR에서 API 변경 가능
- **Reference** — 샘플 구현, 프로덕션 사용 금지

## Foundation 어댑터 (상세)

`common_game_server` v2.0.0은 7개의 안정화된 kcenon 2.0.0 foundation 시스템을
얇은 PIMPL 퍼사드로 감싸 사용합니다:

| 어댑터 | 래핑 대상 (kcenon 2.0.0) | 목적 |
|--------|--------------------------|------|
| `GameLogger` | `logger_system` | 구조화된 JSON 로깅, OTel 상관 ID, 크래시 안전 플러시, 인증 감사 로그 |
| `GameNetworkManager` | `network_system` | Zero-Asio TCP/UDP/WebSocket/QUIC/DTLS, 6바이트 프레이밍, 백프레셔 |
| `GameDatabase` | `database_system` | `connection_pool`, PostgreSQL + SQLite 와이어 바인딩 준비된 명령문 |
| `GameJobScheduler` | `thread_system` | `typed_thread_pool`, `cancellation_token`, 논블로킹 DAG 연속 실행 |
| `GameMetrics` | `monitoring_system` | `performance_monitor`, `health_monitor`, `distributed_tracer`, Prometheus |
| `GameSerializer` | `container_system` | `value_container` MessagePack/JSON 직렬화, `container_schema` |
| `ConfigManager` / `ServiceLocator` | `common_system` | `GameResult<T>`, 음수 `ErrorCode`, DI 컨테이너, 설정 워처, 회로 차단기 |

모든 어댑터는 오류 처리에 `cgs::foundation::GameResult<T>`(`kcenon::common::Result<T>`)를
사용하며, 예외는 어댑터 경계를 넘지 않습니다.

## ECS (상세)

Entity-Component System은 데이터 지향적입니다:

- **엔티티**는 버전 재활용을 갖는 64-bit ID
- **컴포넌트**는 `SparseSet` 기반 풀에 저장 (캐시 친화적 SoA)
- **시스템**은 DAG로 스케줄링되며 의존성이 허용하는 곳에서 병렬 실행
- **쿼리**는 컴파일 타임 컴포넌트 제약을 적용하기 위해 C++20 concepts 사용

성능: 10K 엔티티를 5 ms 미만에 처리 ([`BENCHMARKS.kr.md`](BENCHMARKS.kr.md) 참조).

## 플러그인 (상세)

플러그인은 `cgs::plugin::GamePlugin`을 구현합니다:

```cpp
class GamePlugin {
public:
    virtual Result<void, error_code> on_load(PluginContext&) = 0;
    virtual Result<void, error_code> on_tick(float dt) = 0;
    virtual Result<void, error_code> on_unload() = 0;
};
```

핫 리로드 (`CGS_HOT_RELOAD=ON`)는 **개발 전용**입니다 — 보안과 안정성을 위해
프로덕션 빌드에서는 비활성화됩니다.

샘플 플러그인: `src/plugins/mmorpg/` — ECS 시스템, foundation 어댑터, 이벤트
통신을 보여주는 완전한 MMORPG 게임 루프 레퍼런스.

## 마이크로서비스 (상세)

| 서비스 | 기본 포트 | 핵심 기능 |
|--------|----------|----------|
| GatewayServer | 8080 (TCP), 8081 (WS), 9100 (헬스), QUIC/DTLS 선택 | 클라이언트 라우팅, token bucket 속도 제한, 원격 gRPC 포워딩 |
| AuthServer | 9001 (gRPC), 9101 (헬스) | JWT HS256/RS256, refresh 토큰, SQLite/PostgreSQL 저장소, 감사 로그 |
| LobbyServer | 9002 (gRPC), 9102 (헬스) | ELO 매치메이킹, 파티 관리, 지역 큐 |
| DBProxyServer | 9003 (gRPC), 9103 (헬스) | PostgreSQL + SQLite 연결 풀, LRU 캐시, 와이어 바인딩 SQL |
| GameServer | 9010 (gRPC), 9110 (헬스) | 20 Hz ECS 월드 시뮬레이션, 맵 인스턴스, RoundRobin 분산 노드 |

각 서비스는 YAML로 설정 가능한 독립형 바이너리입니다
([`guides/CONFIGURATION_GUIDE.md`](guides/CONFIGURATION_GUIDE.md)). 5개 서비스
모두 `src/services/runner/`의 `cgs_service_runner`를 공유합니다.

## 성능 목표

| 지표 | 목표 | 검증 방법 |
|------|------|----------|
| 동시 접속자 (CCU) | 클러스터당 10,000+ | 부하 테스트 |
| 메시지 처리량 | 300,000+ msg/sec | 벤치마크 |
| 월드 틱 레이트 | 20 Hz (50 ms) | 연속 |
| 엔티티 처리 | 10,000 엔티티 < 5 ms | 벤치마크 |
| 데이터베이스 p99 지연 | < 50 ms | 부하 테스트 |
| 플러그인 로드 시간 | < 100 ms | 벤치마크 |

측정 수치와 방법론은 [`BENCHMARKS.kr.md`](BENCHMARKS.kr.md)를 참조하세요.

## 범위 외 (Non-Goals)

다음은 의도적으로 `common_game_server`의 일부가 **아닙니다**:

- **클라이언트 SDK** — 본 프로젝트는 서버 프레임워크입니다. 클라이언트 통합은 게임 스튜디오의 몫입니다.
- **에셋 파이프라인** — 게임 스튜디오는 자신만의 에셋 도구체인을 사용합니다.
- **음성 채팅** — 범위 외; 필요한 경우 서드파티 SFU와 통합하세요.
- **안티치트** — 범위 외; EAC와 같은 벤더 솔루션과 통합하세요.
- **물리 시뮬레이션** — ECS는 물리 컴포넌트를 지원하지만 내장 물리 엔진은 없습니다. Bullet/PhysX를 플러그인으로 통합하세요.
- **렌더링** — 서버 전용입니다. 클라이언트 측 렌더링 코드는 없습니다.
- **영속 월드 도구** — 월드 편집기와 콘텐츠 관리는 스튜디오 측입니다.

## 참조

- [`ARCHITECTURE.kr.md`](ARCHITECTURE.kr.md) — 이러한 기능들이 어떻게 결합되는지
- [`API_REFERENCE.kr.md`](API_REFERENCE.kr.md) — 각 기능의 상세 API
- [`ROADMAP.md`](ROADMAP.md) — 계획된 기능
- [`adr/`](adr/) — 이러한 기능을 선택한 이유
