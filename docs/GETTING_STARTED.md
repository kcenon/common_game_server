# Getting Started

> **Audience**: New users who want to build, run, and explore `common_game_server` v2.0.0 in 10 minutes.
> **Time**: ~10 minutes
> **Prerequisites**: Basic familiarity with C++20 and the command line.

## What you'll learn

- How to install prerequisites and build `common_game_server` v2.0.0
- How to run unit, integration, and tutorial example suites
- How to launch microservices locally
- Where to go next in the documentation

## 1. Install prerequisites

| Tool / Library | Minimum version | Purpose |
|----------------|-----------------|---------|
| C++20 compiler | GCC 13+, Clang 16+, Apple Clang 15+, MSVC 2022+ | Build the source |
| CMake | 3.24 | Build orchestration (`CMakePresets.json`) |
| Ninja (recommended) | 1.11 | Fast parallel builds |
| OpenSSL | 3.5.0+ | TLS 1.3, HTTP/2 gRPC, and native QUIC |
| SQLite 3 | 3.x | Embedded database and deterministic tests |
| PostgreSQL / `libpqxx` | PostgreSQL 14+ / `libpqxx` 7.9.2 | Production PostgreSQL backend |
| Git | 2.30 | Source control |

Optional: `yaml-cpp` 0.8.0 and `googletest` 1.15.2 (auto-fetched via `FetchContent` if not installed on the system), `clang-format` 21+, `doxygen` 1.12.0, Docker.

## 2. Clone and build

```bash
git clone https://github.com/kcenon/common_game_server.git
cd common_game_server

# Configure & build with default preset (Release + tests)
cmake --preset default
cmake --build --preset default -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)
```

`cmake/kcenon_deps.cmake` automatically resolves the 7 stable kcenon 2.0.0
systems via installed CMake packages, local sibling checkouts (`../<sys>`),
vcpkg manifest mode (`vcpkg.json`), or pinned 2.0.0 FetchContent SHAs.

## 3. Run the tests

```bash
ctest --preset default --output-on-failure -LE benchmark
```

To build and run the 11 companion tutorial examples as well:

```bash
cmake --preset ci
cmake --build --preset ci -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)
./build-ci/examples/cgs_example_01_result_errors
./build-ci/examples/cgs_example_11_client
```

## 4. Launch a service

Build with `-DCGS_BUILD_SERVICES=ON` (enabled automatically in the `ci` preset):

```bash
./build-ci/src/services/auth/cgs_auth_server --config deploy/config/auth.yaml
```

The Auth service starts its gRPC/HTTP2+TLS endpoint on port `9001` and its
HTTP health/metrics endpoint (`/healthz`, `/readyz`, `/metrics`) on port `9101`.
Stop with `Ctrl+C`.

## 5. Explore the codebase

```
common_game_server/
├── include/cgs/        Public headers (core, ecs, foundation, game, plugin, service)
├── src/                Implementation libraries and 5 service binaries
├── examples/           11 runnable tutorial companion programs
├── tests/              Unit, integration (including 5-service mesh), and benchmark suites
├── deploy/             YAML service configs, Docker Compose, and Kubernetes manifests
└── docs/               Documentation
```

For a complete tour: [`PROJECT_STRUCTURE.md`](PROJECT_STRUCTURE.md).

## 6. Where to go next

| Goal | Document |
|------|----------|
| Understand the architecture | [`ARCHITECTURE.md`](ARCHITECTURE.md) |
| See the full feature list | [`FEATURES.md`](FEATURES.md) |
| Browse the API | [`API_REFERENCE.md`](API_REFERENCE.md) · [Quick reference](API_QUICK_REFERENCE.md) |
| Build options & offline builds | [`guides/BUILD_GUIDE.md`](guides/BUILD_GUIDE.md) |
| Write a custom plugin | [`guides/PLUGIN_DEVELOPMENT_GUIDE.md`](guides/PLUGIN_DEVELOPMENT_GUIDE.md) |
| Deploy to production | [`guides/DEPLOYMENT_GUIDE.md`](guides/DEPLOYMENT_GUIDE.md) |
| See v2.0.0 benchmarks | [`BENCHMARKS.md`](BENCHMARKS.md) |
| Understand the kcenon ecosystem | [`ECOSYSTEM.md`](ECOSYSTEM.md) |
