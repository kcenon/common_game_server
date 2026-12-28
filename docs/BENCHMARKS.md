# Benchmarks

> **English** · [한국어](BENCHMARKS.kr.md)

This document tracks verified performance characteristics of
`common_game_server` **v2.0.0** (built on the 7 stable kcenon 2.0.0 systems).
For detailed methodology, see
[`performance/BENCHMARKS_METHODOLOGY.md`](performance/BENCHMARKS_METHODOLOGY.md).

## Performance Targets vs. Measured (v2.0.0 Release)

Measured on **macOS Apple Silicon (Release, Ninja, AppleClang 21, `-O3`)**
against `common_game_server` v2.0.0 (`develop` @ `d0a92c0`):

| Metric | Target | Measured (v2.0.0 Release) | Status |
|--------|--------|---------------------------|--------|
| World tick rate (6 systems x 10K entities) | 20 Hz (50 ms budget) | 0.1085 ms median / 0.1312 ms p99 (**9,216.6 Hz**) | PASS |
| Sustained tick stability (1,000 ticks) | 0% over 50 ms budget | 0.1080 ms median / 0.1340 ms p99 / 0.1680 ms max (**0.0% over budget**) | PASS |
| ECS component iteration (10K entities) | <= 5.0 ms (SRS-NFR-003) | 0.0100 ms median / 0.0155 ms p99 | PASS |
| ECS component add (10K entities) | -- | 0.0735 ms median (**135.98M adds/sec**) | PASS |
| ECS entity lifecycle (10K create + 2 comps + destroy) | -- | 1.8282 ms median (**10.94M/sec**) | PASS |
| Message serialization (64-byte wire frame) | >= 300,000 msg/sec (SRS-NFR-001) | **85.34M msg/sec** serialize / **85.74M msg/sec** deserialize / **42.70M msg/sec** round-trip | PASS |
| DBProxy LRU cache latency (8 threads, 80K ops) | < 50.0 ms p99 | **0.0897 ms** p99 read (74,052 ops/sec, 100% hit) / **0.1150 ms** p99 write / **0.1003 ms** p99 80/20 mixed | PASS |
| Plugin full startup (`MMORPGPlugin`) | < 100.0 ms (SRS-NFR-006) | **0.0024 ms** median / **0.0039 ms** p99 | PASS |
| ECS memory footprint (1,000 players) | <= 100.0 MB / 1K players (SRS-NFR-005) | **1.19 MB** theoretical / **4.14 MB** RSS delta | PASS |
| GameServer 1K CCU (10 instances) | < 50.0 ms P95 tick | **0.031 ms** P95 tick / **2.02M players/sec** join / **7.41M players/sec** leave (8.98x sub-linear scaling for 10x instances) | PASS |

### Payload Size Impact on Message Round-Trip Throughput

| Profile | Wire Size | Measured Throughput | Status |
|---------|-----------|---------------------|--------|
| Heartbeat | 10 B | 41.85M msg/sec | PASS |
| SpellCast | 30 B | 38.01M msg/sec | PASS |
| Movement | 38 B | 35.49M msg/sec | PASS |
| Chat | 134 B | 40.01M msg/sec | PASS |
| InventoryUpdate | 262 B | 28.14M msg/sec | PASS |
| WorldState | 518 B | 19.91M msg/sec | PASS |

## Benchmark Suite

All benchmark suites live under [`tests/benchmark/`](../tests/benchmark/) as
GoogleTest executables tagged with the CTest `benchmark` label:

| CMake Target | Coverage |
|--------------|----------|
| `cgs_ecs_component_storage_benchmark_tests` | SparseSet add, iteration (10K), random access, remove, entity lifecycle |
| `cgs_ecs_system_scheduler_benchmark_tests` | 6-system 10K-entity world tick, topological sort build, 1,000-tick stability |
| `cgs_ecs_memory_profiling_benchmark_tests` | Per-component breakdown, RSS delta, linear scaling, reclamation |
| `cgs_plugin_load_benchmark_tests` | `MMORPGPlugin` startup, construction overhead, 100x load/unload cycles |
| `cgs_message_serialization_benchmark_tests` | 6-byte `NetworkMessage` serialize, deserialize, round-trip, payload scaling |
| `cgs_service_dbproxy_benchmark_tests` | Multi-threaded LRU cache read, write, and 80/20 mixed p99 latency |
| `cgs_game_ccu_benchmark_tests` | 1K CCU join/leave throughput, tick latency under load, scaling linearity |
| `cgs_foundation_network_throughput_tests` | Live loopback TCP message throughput |

## Running Benchmarks Locally

```bash
# Configure a Release build with benchmarks enabled
cmake -S . -B build-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCGS_BUILD_BENCHMARKS=ON
cmake --build build-bench -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)

# Run all benchmark suites via CTest
ctest --test-dir build-bench -L benchmark --verbose

# Run an individual benchmark binary
./build-bench/tests/cgs_ecs_system_scheduler_benchmark_tests
./build-bench/tests/cgs_message_serialization_benchmark_tests
```

## Hardware Reference

| Environment | Spec |
|-------------|------|
| Local Reference (above table) | macOS Apple Silicon, AppleClang 21, Ninja Release |
| GitHub Actions Linux | `ubuntu-24.04`, 4 vCPU, 16 GB RAM, GCC 13 |
| GitHub Actions macOS | `macos-15`, Apple Silicon |

For production hardware sizing, see [`PRODUCTION_QUALITY.md`](PRODUCTION_QUALITY.md).

## Continuous Tracking

Manual benchmark runs can be triggered via GitHub Actions:

```bash
gh workflow run benchmarks.yml -R kcenon/common_game_server
```

## See Also

- [`performance/BENCHMARKS_METHODOLOGY.md`](performance/BENCHMARKS_METHODOLOGY.md) -- Measurement methodology
- [`PRODUCTION_QUALITY.md`](PRODUCTION_QUALITY.md) -- SLA targets
- [`FEATURES.md`](FEATURES.md) -- Feature summary
- [`ARCHITECTURE.md`](ARCHITECTURE.md) -- Architectural rationale
