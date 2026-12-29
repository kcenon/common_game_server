# 벤치마크

> [English](BENCHMARKS.md) · **한국어**

본 문서는 7개의 안정화된 kcenon 2.0.0 생태계 모듈 위에 구축된
`common_game_server` **v2.0.0**의 실측 성능 특성을 기록합니다. 상세 방법론은
[`performance/BENCHMARKS_METHODOLOGY.md`](performance/BENCHMARKS_METHODOLOGY.md)
를 참조하세요.

## 성능 목표 vs 실측 (v2.0.0 Release)

**macOS Apple Silicon (Release, Ninja, AppleClang 21, `-O3`)** 환경에서
`common_game_server` v2.0.0 (`develop` @ `d0a92c0`) 기준으로 측정한 결과입니다:

| 지표 | 목표 | 실측값 (v2.0.0 Release) | 상태 |
|------|------|-------------------------|------|
| 월드 틱 레이트 (6개 시스템 x 10K 엔티티) | 20 Hz (50 ms 예산) | 중앙값 0.1085 ms / p99 0.1312 ms (**9,216.6 Hz**) | PASS |
| 지속 틱 안정성 (1,000 연속 틱) | 50 ms 예산 초과 0% | 중앙값 0.1080 ms / p99 0.1340 ms / 최대 0.1680 ms (**초과 0.0%**) | PASS |
| ECS 컴포넌트 순회 (10K 엔티티) | <= 5.0 ms (SRS-NFR-003) | 중앙값 0.0100 ms / p99 0.0155 ms | PASS |
| ECS 컴포넌트 추가 (10K 엔티티) | -- | 중앙값 0.0735 ms (**135.98M adds/sec**) | PASS |
| ECS 엔티티 수명주기 (10K 생성 + 2컴포넌트 + 소멸) | -- | 중앙값 1.8282 ms (**10.94M/sec**) | PASS |
| 메시지 직렬화 (64바이트 와이어 프레임) | >= 300,000 msg/sec (SRS-NFR-001) | 직렬화 **85.34M msg/sec** / 역직렬화 **85.74M msg/sec** / 왕복 **42.70M msg/sec** | PASS |
| DBProxy LRU 캐시 지연 (8스레드, 80K ops) | p99 < 50.0 ms | 읽기 p99 **0.0897 ms** (74,052 ops/sec, 적중률 100%) / 쓰기 p99 **0.1150 ms** / 80:20 혼합 p99 **0.1003 ms** | PASS |
| 플러그인 전체 기동 (`MMORPGPlugin`) | < 100.0 ms (SRS-NFR-006) | 중앙값 **0.0024 ms** / p99 **0.0039 ms** | PASS |
| ECS 메모리 점유량 (1,000 플레이어) | <= 100.0 MB / 1K 플레이어 (SRS-NFR-005) | 이론치 **1.19 MB** / 실측 RSS 증가 **4.14 MB** | PASS |
| GameServer 1K CCU (10 인스턴스) | P95 틱 < 50.0 ms | P95 틱 **0.031 ms** / 입장 **2.02M players/sec** / 퇴장 **7.41M players/sec** (10배 인스턴스당 8.98배 선형 이하 확장) | PASS |

### 페이로드 크기별 메시지 왕복 처리량

| 프로파일 | 와이어 크기 | 실측 처리량 | 상태 |
|----------|-------------|-------------|------|
| Heartbeat | 10 B | 41.85M msg/sec | PASS |
| SpellCast | 30 B | 38.01M msg/sec | PASS |
| Movement | 38 B | 35.49M msg/sec | PASS |
| Chat | 134 B | 40.01M msg/sec | PASS |
| InventoryUpdate | 262 B | 28.14M msg/sec | PASS |
| WorldState | 518 B | 19.91M msg/sec | PASS |

## 벤치마크 스위트

모든 벤치마크 스위트는 [`tests/benchmark/`](../tests/benchmark/) 아래에 위치하며
CTest `benchmark` 라벨이 지정된 GoogleTest 실행 파일로 구성됩니다:

| CMake 타겟 | 측정 범위 |
|------------|-----------|
| `cgs_ecs_component_storage_benchmark_tests` | SparseSet 추가, 10K 순회, 임의 접근, 제거, 엔티티 수명주기 |
| `cgs_ecs_system_scheduler_benchmark_tests` | 6-시스템 10K 엔티티 월드 틱, 위상 정렬 빌드, 1,000 틱 안정성 |
| `cgs_ecs_memory_profiling_benchmark_tests` | 컴포넌트별 메모리 분석, RSS 증가량, 선형 확장성, 해제 회수 |
| `cgs_plugin_load_benchmark_tests` | `MMORPGPlugin` 기동, 생성 오버헤드, 100회 로드/언로드 사이클 |
| `cgs_message_serialization_benchmark_tests` | 6바이트 `NetworkMessage` 직렬화/역직렬화/왕복, 페이로드 크기 영향 |
| `cgs_service_dbproxy_benchmark_tests` | 멀티스레드 LRU 캐시 읽기/쓰기/80:20 혼합 p99 지연 |
| `cgs_game_ccu_benchmark_tests` | 1K CCU 입장/퇴장 처리량, 부하 하 틱 지연, 인스턴스 확장 선형성 |
| `cgs_foundation_network_throughput_tests` | 루프백 TCP 메시지 처리량 |

## 로컬에서 벤치마크 실행

```bash
# 벤치마크를 활성화한 Release 빌드 구성
cmake -S . -B build-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCGS_BUILD_BENCHMARKS=ON
cmake --build build-bench -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)

# CTest로 전체 벤치마크 스위트 실행
ctest --test-dir build-bench -L benchmark --verbose

# 개별 벤치마크 바이너리 직접 실행
./build-bench/tests/cgs_ecs_system_scheduler_benchmark_tests
./build-bench/tests/cgs_message_serialization_benchmark_tests
```

## 하드웨어 기준

| 환경 | 사양 |
|------|------|
| 로컬 기준 (상단 표) | macOS Apple Silicon, AppleClang 21, Ninja Release |
| GitHub Actions Linux | `ubuntu-24.04`, 4 vCPU, 16 GB RAM, GCC 13 |
| GitHub Actions macOS | `macos-15`, Apple Silicon |

프로덕션 하드웨어 사이징은 [`PRODUCTION_QUALITY.kr.md`](PRODUCTION_QUALITY.kr.md)를 참조하세요.

## 연속 추적

수동으로 벤치마크 워크플로를 실행하려면:

```bash
gh workflow run benchmarks.yml -R kcenon/common_game_server
```

## 참조

- [`performance/BENCHMARKS_METHODOLOGY.md`](performance/BENCHMARKS_METHODOLOGY.md) — 측정 방법론
- [`PRODUCTION_QUALITY.kr.md`](PRODUCTION_QUALITY.kr.md) — SLA 목표
- [`FEATURES.kr.md`](FEATURES.kr.md) — 기능 요약
- [`ARCHITECTURE.kr.md`](ARCHITECTURE.kr.md) — 아키텍처 근거
