# Common Game Server

[![CI](https://github.com/kcenon/common_game_server/actions/workflows/ci.yml/badge.svg)](https://github.com/kcenon/common_game_server/actions/workflows/ci.yml)
[![Code Coverage](https://github.com/kcenon/common_game_server/actions/workflows/coverage.yml/badge.svg)](https://github.com/kcenon/common_game_server/actions/workflows/coverage.yml)
[![API Docs](https://github.com/kcenon/common_game_server/actions/workflows/build-Doxygen.yaml/badge.svg)](https://github.com/kcenon/common_game_server/actions/workflows/build-Doxygen.yaml)
[![GitHub Pages](https://img.shields.io/badge/docs-gh--pages-blue)](https://kcenon.github.io/common_game_server/)
[![License](https://img.shields.io/badge/license-BSD%203--Clause-blue.svg)](LICENSE)
[![Language](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](https://en.cppreference.com/w/cpp/20)

> English: [README.md](README.md)

7개의 안정화된 [kcenon 2.0.0](docs/ECOSYSTEM.md) 생태계 모듈(`common_system`,
`thread_system`, `container_system`, `logger_system`, `monitoring_system`,
`database_system`, `network_system`) 위에 구축된 프로덕션 준비 C++20 게임 서버
프레임워크(v2.0.0)입니다.

## 주요 기능

- **Entity-Component System (ECS)** — 데이터 지향 `SparseSet` 설계, 병렬 실행, 컴파일 타임 컴포넌트 쿼리
- **플러그인 아키텍처** — `IPlugin` 경계, 핫 리로드(개발용), 의존성 해결, 이벤트 통신
- **분산 마이크로서비스** — HTTP/2+TLS gRPC 메시로 연결된 5개의 수평 확장 서비스 (Auth, Gateway, Game, Lobby, DBProxy)
- **7개의 kcenon 2.0.0 Foundation 어댑터** — 로깅, Zero-Asio 네트워킹(TCP/UDP/WebSocket/QUIC/DTLS/gRPC), PostgreSQL + SQLite 커넥션 풀, 스레딩, 모니터링, MessagePack/JSON 직렬화, DI/설정/복원력
- **게임 로직 시스템** — Object, Combat, World, AI (BehaviorTree), Quest, Inventory
- **보안** — JWT HS256/RS256 서명, TLS 1.3(gRPC/QUIC/DTLS 필수), 토큰 버킷 속도 제한, 와이어 바인딩 SQL 준비된 명령문, 감사 로깅
- **신뢰성** — WAL + MessagePack 스냅샷, 회로 차단기, 우아한 종료, `http_server` 기반 헬스/메트릭 엔드포인트(`/healthz`, `/readyz`, `/metrics`)
- **클라우드 네이티브** — Kubernetes 지원 (HPA, StatefulSet, PDB, Prometheus/Grafana)
- **관측성** — OTel 상관 ID 포함 JSON 로깅, Prometheus 메트릭, gRPC 구간 W3C `traceparent` 분산 추적
- **Doxygen API 문서** — 소스 주석에서 자동 생성

전체 기능 매트릭스: [`docs/FEATURES.kr.md`](docs/FEATURES.kr.md)

## 아키텍처

```
+-------------------------------------------------------------------+
|                      COMMON GAME SERVER                            |
+-------------------------------------------------------------------+
|  Layer 6: 플러그인 계층 (MMORPG, 배틀로얄, RTS, 커스텀)             |
|           핫 리로드, 의존성 해결, 이벤트 통신                       |
+-------------------------------------------------------------------+
|  Layer 5: 게임 로직 계층                                            |
|           Object, Combat, World, AI, Quest, Inventory              |
+-------------------------------------------------------------------+
|  Layer 4: 코어 ECS 계층                                             |
|           Entity, Component, System Scheduler, Query, 병렬 실행     |
+-------------------------------------------------------------------+
|  Layer 3: 서비스 계층                                               |
|           Auth, Gateway, Game, Lobby, DBProxy                      |
+-------------------------------------------------------------------+
|  Layer 2: FOUNDATION 어댑터 계층                                   |
|           Result<T,E> 패턴, 예외 사용 안 함                         |
+-------------------------------------------------------------------+
|  Layer 1: 7개의 KCENON FOUNDATION 시스템                            |
|           common, thread, logger, network, database, container,    |
|           monitoring                                               |
+-------------------------------------------------------------------+
```

상세 아키텍처: [`docs/ARCHITECTURE.kr.md`](docs/ARCHITECTURE.kr.md)

## 생태계 위치

`common_game_server` v2.0.0은 안정화된 7개 kcenon 2.0.0 모듈을 소비하는
**애플리케이션 계층 프레임워크**입니다(알파/베타/실험 모듈인
`messaging_system`, `file_trans_system`, Redis, MongoDB는 제외).

```
Tier 0  common_system        ◀── Result<T>, DI, 설정, 회로 차단기, 이벤트 버스
Tier 1  thread_system, container_system
Tier 2  logger_system
Tier 3  monitoring_system, database_system (PostgreSQL + SQLite)
Tier 4  network_system (Zero-Asio TCP/UDP/WS/QUIC/DTLS, HTTP, gRPC/HTTP2+TLS)
App     common_game_server   ◀── 본 프로젝트 (v2.0.0)
```

전체 생태계 맵: [`docs/ECOSYSTEM.md`](docs/ECOSYSTEM.md) ·
의존성 매트릭스: [`DEPENDENCY_MATRIX.md`](DEPENDENCY_MATRIX.md)

## 성능 목표 vs 실측 (v2.0.0)

| 지표 | 목표 | 실측 (Release) |
|------|------|----------------|
| 월드 틱 레이트 (10K 엔티티, 6개 시스템) | 20 Hz (50 ms 예산) | 0.11 ms 중앙값 / 0.13 ms p99 (9,216 Hz) |
| 엔티티 컴포넌트 순회 (10K) | <5 ms | 0.010 ms 중앙값 / 0.016 ms p99 |
| 메시지 직렬화 (64 B 프레임) | 300K+ msg/sec | 85.3M msg/sec (왕복 42.7M) |
| DBProxy 캐시 지연 (p99) | <50 ms | 읽기 0.090 ms / 쓰기 0.115 ms |
| 플러그인 로드 시간 | <100 ms | 0.0024 ms 중앙값 / 0.0039 ms p99 |
| 1K CCU 틱 지연 (10 인스턴스) | <50 ms P95 | 0.031 ms P95 (RSS 증가 4.14 MB) |

상세 벤치마크: [`docs/BENCHMARKS.kr.md`](docs/BENCHMARKS.kr.md)

## 기술 스택

| 컴포넌트 | 기술 |
|---------|------|
| 언어 | C++20 |
| 빌드 시스템 | CMake 3.24+ (presets 사용, Ninja 권장) |
| 의존성 해결 | `cmake/kcenon_deps.cmake` (패키지 / 로컬 형제 체크아웃 / FetchContent / vcpkg) |
| TLS 및 QUIC | OpenSSL 3.5.0+ |
| 데이터베이스 | PostgreSQL 14+ (`libpqxx` 7.9.2) 및 SQLite 3 |
| 컨테이너 | Docker + Docker Compose |
| 오케스트레이션 | Kubernetes (HPA, StatefulSet, PDB) |
| 모니터링 | Prometheus + Grafana + Zipkin/OTel W3C 분산 추적 |
| 코드 스타일 | clang-format 21 (Google 기반) |
| 문서화 | Doxygen 1.12.0 |

## 시작하기

### 사전 요구 사항

- C++20 컴파일러 (GCC 13+, Clang 16+, Apple Clang 15+, MSVC 2022+)
- CMake 3.24 이상 (Ninja 권장)
- OpenSSL 3.5.0 이상 (TLS 1.3, HTTP/2 gRPC, 네이티브 QUIC 필수)
- SQLite 3 (임베디드/테스트용 기본 지원) 및 PostgreSQL 14+ / `libpqxx` 7.9.2
- Docker (선택 사항, 컨테이너 배포용)

### 소스에서 빌드

```bash
git clone https://github.com/kcenon/common_game_server.git
cd common_game_server

# CMake 프리셋으로 구성 및 빌드
cmake --preset default
cmake --build --preset default -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)

# 단위 및 통합 테스트 실행
ctest --preset default --output-on-failure -LE benchmark
```

단계별 튜토리얼: [`docs/GETTING_STARTED.md`](docs/GETTING_STARTED.md) ·
전체 빌드 가이드: [`docs/guides/BUILD_GUIDE.md`](docs/guides/BUILD_GUIDE.md)

### 서비스 실행

```bash
cmake --preset ci
cmake --build --preset ci -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)

./build-ci/src/services/auth/cgs_auth_server --config deploy/config/auth.yaml
./build-ci/src/services/gateway/cgs_gateway_server --config deploy/config/gateway.yaml
./build-ci/src/services/game/cgs_game_server --config deploy/config/game.yaml
```

### Docker 배포

```bash
cd deploy
docker compose up --build
```

### Kubernetes 배포

```bash
kubectl apply -f deploy/k8s/base/
```

프로덕션 배포: [`docs/guides/DEPLOYMENT_GUIDE.md`](docs/guides/DEPLOYMENT_GUIDE.md)

## 마이크로서비스

| 서비스 | 설명 | gRPC / 클라이언트 포트 | 헬스 포트 |
|--------|------|------------------------|-----------|
| GatewayServer | 클라이언트 TCP/WS/QUIC/DTLS 라우팅, 속도 제한, 원격 gRPC 포워딩 | 8080 (TCP) / 8081 (WS) | 9100 |
| AuthServer | JWT HS256/RS256 인증, SQLite/PostgreSQL 저장소, 감사 로깅 | 9001 (gRPC) | 9101 |
| LobbyServer | ELO 매치메이킹, 파티 관리, 지역 기반 큐 | 9002 (gRPC) | 9102 |
| DBProxyServer | `connection_pool`, LRU 캐시, 읽기 복제본 라우팅, 와이어 바인딩 SQL | 9003 (gRPC) | 9103 |
| GameServer | 20 Hz ECS 월드 시뮬레이션, 맵 인스턴스, RoundRobin 분산 노드 | 9010 (gRPC) | 9110 |

## 문서

| 카테고리 | 문서 |
|---|---|
| 색인 | [`docs/README.md`](docs/README.md) |
| 빠른 시작 | [`docs/GETTING_STARTED.md`](docs/GETTING_STARTED.md) |
| 기능 | [`docs/FEATURES.kr.md`](docs/FEATURES.kr.md) |
| 아키텍처 | [`docs/ARCHITECTURE.kr.md`](docs/ARCHITECTURE.kr.md) |
| API 레퍼런스 | [`docs/API_REFERENCE.kr.md`](docs/API_REFERENCE.kr.md) · [빠른 참조](docs/API_QUICK_REFERENCE.md) |
| 벤치마크 | [`docs/BENCHMARKS.kr.md`](docs/BENCHMARKS.kr.md) |
| 프로덕션 품질 | [`docs/PRODUCTION_QUALITY.kr.md`](docs/PRODUCTION_QUALITY.kr.md) |
| 프로젝트 구조 | [`docs/PROJECT_STRUCTURE.kr.md`](docs/PROJECT_STRUCTURE.kr.md) |
| 로드맵 | [`docs/ROADMAP.md`](docs/ROADMAP.md) |
| 변경 이력 | [`CHANGELOG.md`](CHANGELOG.md) |
| 생태계 | [`docs/ECOSYSTEM.md`](docs/ECOSYSTEM.md) |
| ADR 기록 | [`docs/adr/`](docs/adr/) |

### How-to 가이드
[빌드](docs/guides/BUILD_GUIDE.md) ·
[배포](docs/guides/DEPLOYMENT_GUIDE.md) ·
[설정](docs/guides/CONFIGURATION_GUIDE.md) ·
[테스트](docs/guides/TESTING_GUIDE.md) ·
[플러그인 개발](docs/guides/PLUGIN_DEVELOPMENT_GUIDE.md) ·
[문제 해결](docs/guides/TROUBLESHOOTING.md) ·
[FAQ](docs/guides/FAQ.md)

### 심화 주제
[ECS 심층 분석](docs/advanced/ECS_DEEP_DIVE.md) ·
[Foundation 어댑터](docs/advanced/FOUNDATION_ADAPTERS.md) ·
[프로토콜 명세](docs/advanced/PROTOCOL_SPECIFICATION.md) ·
[데이터베이스 스키마](docs/advanced/DATABASE_SCHEMA.md)

## CI/CD 파이프라인

본 프로젝트는 모든 푸시와 풀 리퀘스트에 대해 6개의 자동화된 워크플로를 실행합니다:

| 워크플로 | 설명 | 트리거 |
|---------|------|--------|
| **CI** | Lint (clang-format) → 빌드 & 테스트 (3개 구성) | push, PR |
| **Code Coverage** | lcov 커버리지 보고서 | push, PR |
| **API Docs** | Doxygen 문서 생성 | push, PR |
| **Benchmarks** | 성능 벤치마크 스위트 | 수동 |
| **Load Test** | CCU 검증 스크립트 | 수동 |
| **Chaos Tests** | 장애 주입 및 복원력 테스트 | 수동 |

CI 가이드: [`docs/contributing/CI_CD_GUIDE.md`](docs/contributing/CI_CD_GUIDE.md)

## 기여하기

기여를 환영합니다! 개발 워크플로, 코딩 표준, PR 프로세스에 대한 자세한 내용은
[`CONTRIBUTING.md`](CONTRIBUTING.md)를 참조하세요.

- **행동 강령** — [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md)
- **보안 정책** — [`SECURITY.md`](SECURITY.md)
- **버전 정책** — [`VERSIONING.md`](VERSIONING.md)
- **코딩 표준** — [`docs/contributing/CODING_STANDARDS.md`](docs/contributing/CODING_STANDARDS.md)

### 코드 스타일

본 프로젝트는 clang-format 21+ (Google 기반, 4-space 들여쓰기, 100열 제한)을
사용합니다. CI는 모든 PR에서 포맷팅을 강제합니다. 로컬에서 확인하려면:

```bash
find include/cgs src -name '*.hpp' -o -name '*.cpp' | xargs clang-format --dry-run --Werror
```

### Git Blame

`git blame`에서 대량 포맷팅 커밋을 건너뛰려면:

```bash
git config blame.ignoreRevsFile .git-blame-ignore-revs
```

## 라이선스

본 프로젝트는 BSD 3-Clause 라이선스로 배포됩니다 — 자세한 내용은
[LICENSE](LICENSE) 파일을 참조하세요. 서드파티 의존성 라이선스:
[LICENSE-THIRD-PARTY](LICENSE-THIRD-PARTY) 및 [NOTICES](NOTICES).
