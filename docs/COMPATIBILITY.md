# Compatibility

This document tracks the supported C++ standards, compilers, platforms, and
runtime versions for `common_game_server` v2.0.0.

## C++ Standard

**Minimum**: C++20

`common_game_server` makes extensive use of C++20 features:
- Concepts (`std::same_as`, `kcenon::common::concepts`, custom ECS query concepts)
- Three-way comparison (`<=>`)
- `std::span`, `std::format`, `std::jthread`
- `constexpr` error categories and type-safe ID wrappers

## Compilers

| Compiler | Minimum Version | Tested in CI |
|----------|----------------|--------------|
| GCC | 13 | Yes (ubuntu-24.04 Debug + Release + Coverage) |
| Clang | 16 | Supported |
| Apple Clang | 15 | Yes (macos-15 Release) |
| MSVC | 2022 (19.30+) | Best-effort, no CI |

## Platforms

| Platform | Support Level | CI Coverage |
|----------|---------------|-------------|
| Ubuntu 24.04 (x86_64) | First-class | Debug + Release + Coverage |
| macOS 15+ (Apple Silicon) | First-class | Release |
| Debian 12+ (x86_64) | Best-effort | None |
| Windows 10/11 (MSVC 2022) | Best-effort | None |
| Linux (aarch64) | Best-effort | None |

## CMake & TLS

- **Minimum CMake**: **3.24** (presets in [`../CMakePresets.json`](../CMakePresets.json); Conan 2 removed in v2.0.0)
- **OpenSSL**: **3.5.0+** required for native QUIC (RFC 9000), DTLS 1.2+, and TLS 1.3 HTTP/2+gRPC (ADR-028)

## Database

Supported backends via `kcenon::database_system` 2.0.0:

- **PostgreSQL 14+** (`libpq` + C++20 `libpqxx` 7.9.2) -- production primary and read replicas (`$1..$N` wire-bound prepared statements)
- **SQLite 3** -- embedded deployments, local development, and deterministic CI tests (`?` wire-bound prepared statements)

Experimental backends (`USE_REDIS`, `USE_MONGODB`) are disabled in v2.0.0.

## Container & Kubernetes

- **Docker**: 24+ (Podman 4+ / containerd 1.7+ best-effort)
- **Kubernetes**: 1.27+ (HPA v2, PDB, StatefulSet, ConfigMap)

## Semantic Versioning & ABI Stability

`common_game_server` v2.0.0 follows [Semantic Versioning 2.0.0](../VERSIONING.md).
Breaking API or wire-protocol changes require a MAJOR version bump.

Plugin shared libraries must be compiled with the same C++ standard (C++20),
compiler family, standard library, and `PLUGIN_ABI_VERSION`.

## See Also

- [`../VERSIONING.md`](../VERSIONING.md) -- Versioning policy
- [`../DEPENDENCY_MATRIX.md`](../DEPENDENCY_MATRIX.md) -- kcenon 2.0.0 dependency matrix
- [`PRODUCTION_QUALITY.md`](PRODUCTION_QUALITY.md) -- SLOs and quality gates
- [`DEPRECATION.md`](DEPRECATION.md) -- Deprecated APIs
