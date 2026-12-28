# Build Guide

This guide walks through building `common_game_server` v2.0.0 from source on
Linux, macOS, and Windows.

## Prerequisites

| Tool / Library | Minimum version | Ubuntu 24.04 | macOS 15 (Homebrew) |
|----------------|-----------------|--------------|---------------------|
| C++20 compiler | GCC 13+, Clang 16+, Apple Clang 15+ | `sudo apt install build-essential` | `xcode-select --install` |
| CMake | 3.24 | `sudo apt install cmake ninja-build` | `brew install cmake ninja` |
| OpenSSL | 3.5.0+ | Build/install OpenSSL 3.5.0+ (`OPENSSL_ROOT_DIR`) | `brew install openssl@3` |
| Database libs | SQLite 3, PostgreSQL `libpq`, `libpqxx` 7.9.2 | `sudo apt install libsqlite3-dev libpq-dev` + `libpqxx` 7.9.2 | `brew install sqlite3 libpq libpqxx` |
| YAML & Tests | `yaml-cpp` 0.8.0, `googletest` 1.15.2 | `sudo apt install libyaml-cpp-dev libgtest-dev` (or FetchContent) | `brew install yaml-cpp googletest` |
| Doxygen (optional) | 1.12.0 | `sudo apt install doxygen` | `brew install doxygen` |

> **Note**: Conan 2 was removed in `common_game_server` v2.0.0. Dependency
> resolution is handled natively by CMake (`cmake/kcenon_deps.cmake`) and
> optional vcpkg manifest mode (`vcpkg.json`).

## Quick Build

```bash
git clone https://github.com/kcenon/common_game_server.git
cd common_game_server

# Configure with CMake preset
cmake --preset default

# Build
cmake --build --preset default -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)

# Test (unit + integration)
ctest --preset default --output-on-failure -LE benchmark
```

## Build Configurations (CMake Presets)

Standard presets defined in [`../../CMakePresets.json`](../../CMakePresets.json):

| Preset | Build Type | Tests | Benchmarks | Services | Examples | Sanitizers / Coverage |
|--------|-----------|-------|------------|----------|----------|-----------------------|
| `default` | Release | On | Off | Off | Off | Off |
| `debug` | Debug | On | On | Off | On | Coverage On |
| `release` | Release | Off | Off | Off | Off | Off |
| `asan` | Debug | On | On | Off | On | ASan + UBSan |
| `tsan` | Debug | On | On | Off | On | ThreadSanitizer |
| `ci` | RelWithDebInfo | On | On | On | On | Off |

Use a preset with `--preset <name>`:

```bash
cmake --preset ci
cmake --build --preset ci -j$(nproc 2>/dev/null || sysctl -n hw.ncpu)
ctest --test-dir build-ci --output-on-failure -LE benchmark
```

## Build Options

| Option | Default | Effect |
|--------|---------|--------|
| `CGS_BUILD_TESTS` | `ON` | Build unit and integration tests |
| `CGS_BUILD_BENCHMARKS` | `OFF` | Build GTest-based performance benchmarks |
| `CGS_BUILD_EXAMPLES` | `OFF` | Build 11 companion tutorial examples (`examples/`) |
| `CGS_BUILD_SERVICES` | `OFF` | Build 5 standalone service binaries |
| `CGS_HOT_RELOAD` | `OFF` | Enable plugin hot reload (development only) |
| `CGS_ENABLE_SANITIZERS` | `OFF` | Enable ASan + UBSan |
| `CGS_ENABLE_COVERAGE` | `OFF` | Enable gcov instrumentation |
| `CGS_PREFER_LOCAL_KCENON` | auto | Prefer local sibling `../<system>` checkouts when present |

## Dependency Resolution (`cmake/kcenon_deps.cmake`)

`common_game_server` resolves the **7 stable kcenon 2.0.0 systems** in
topological tier order using a 3-step fallback chain:

1. **Installed CMake packages** (`find_package(<sys> CONFIG)` via `CMAKE_PREFIX_PATH` or `vcpkg` manifest mode).
2. **Local sibling checkouts** (`../<system>` or `$ENV{<SYSTEM>_ROOT}`, e.g. `COMMON_SYSTEM_ROOT`, `NETWORK_SYSTEM_ROOT`).
3. **Pinned `FetchContent` commits** verified against kcenon 2.0.0.

On macOS, `cmake/kcenon_deps.cmake` auto-detects Homebrew `openssl@3` when
`OPENSSL_ROOT_DIR` is unset. On Linux with a custom OpenSSL 3.5+ prefix (as in
GitHub Actions `/opt/cgs-deps`), pass:

```bash
cmake -S . -B build -G Ninja \
  -DOPENSSL_ROOT_DIR=/opt/cgs-deps \
  -DCMAKE_PREFIX_PATH=/opt/cgs-deps \
  -DCGS_BUILD_TESTS=ON -DCGS_BUILD_SERVICES=ON
```

## Offline Builds

Place the 7 kcenon 2.0.0 repositories alongside `common_game_server/` (or point
`COMMON_SYSTEM_ROOT`, `THREAD_SYSTEM_ROOT`, `CONTAINER_SYSTEM_ROOT`,
`LOGGER_SYSTEM_ROOT`, `MONITORING_SYSTEM_ROOT`, `DATABASE_SYSTEM_ROOT`,
`NETWORK_SYSTEM_ROOT` to local checkouts) and install `yaml-cpp` and `gtest`
via your OS package manager:

```bash
cmake --preset default -DCGS_PREFER_LOCAL_KCENON=ON
cmake --build --preset default -j
```

## Generating Doxygen Documentation

```bash
doxygen Doxyfile
open docs/api/html/index.html      # macOS
xdg-open docs/api/html/index.html  # Linux
```

## Verifying the Build

```bash
# Run all unit and integration tests
ctest --test-dir build --output-on-failure -LE benchmark -j8

# Run benchmarks (configure with -DCGS_BUILD_BENCHMARKS=ON)
ctest --test-dir build -L benchmark --verbose

# Check formatting (CI enforces clang-format 21.1.8)
find include/cgs src -name '*.hpp' -o -name '*.cpp' | xargs clang-format --dry-run --Werror
```

## See Also

- [`../GETTING_STARTED.md`](../GETTING_STARTED.md) -- 10-minute quick start
- [`CONFIGURATION_GUIDE.md`](CONFIGURATION_GUIDE.md) -- Service YAML configuration
- [`DEPLOYMENT_GUIDE.md`](DEPLOYMENT_GUIDE.md) -- Docker and Kubernetes deployment
- [`TROUBLESHOOTING.md`](TROUBLESHOOTING.md) -- Common build issues
