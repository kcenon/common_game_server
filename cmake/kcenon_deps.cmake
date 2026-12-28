# kcenon_deps.cmake -- Resolution for third-party and kcenon 2.0.0 ecosystem libraries.
#
# Resolves ONLY the 7 stable kcenon 2.0.0 systems in topological tier order:
#   Tier 0: common_system
#   Tier 1: thread_system, container_system
#   Tier 2: logger_system
#   Tier 3: monitoring_system, database_system (PostgreSQL + SQLite only)
#   Tier 4: network_system (Zero-Asio, OpenSSL 3.5+)
#
# Alpha/beta and experimental modules (messaging_system, file_trans_system,
# Redis, MongoDB) are strictly excluded.
#
# Resolution strategy per kcenon library:
#   1. Installed CMake package (find_package CONFIG) when CGS_PREFER_LOCAL_KCENON=OFF
#      or already present via CMAKE_PREFIX_PATH / vcpkg.
#   2. Sibling local checkout (${CMAKE_CURRENT_SOURCE_DIR}/../<sys> or $ENV{<SYS>_ROOT}).
#   3. FetchContent pinned to verified 2.0.0 commit SHAs.

include(FetchContent)

set(FETCHCONTENT_QUIET ON)

# Auto-detect Homebrew OpenSSL 3.5+ on macOS when OPENSSL_ROOT_DIR is unset.
if(APPLE AND NOT DEFINED OPENSSL_ROOT_DIR AND NOT DEFINED ENV{OPENSSL_ROOT_DIR})
    execute_process(
        COMMAND brew --prefix openssl@3
        OUTPUT_VARIABLE _cgs_brew_openssl
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(_cgs_brew_openssl AND EXISTS "${_cgs_brew_openssl}")
        set(OPENSSL_ROOT_DIR "${_cgs_brew_openssl}" CACHE PATH "OpenSSL 3.5+ root directory")
        list(PREPEND CMAKE_PREFIX_PATH "${_cgs_brew_openssl}")
        message(STATUS "CGS: Auto-detected Homebrew OpenSSL at ${_cgs_brew_openssl}")
    endif()
endif()

# Default to local sibling checkouts when present alongside common_game_server.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../common_system/CMakeLists.txt")
    set(_cgs_prefer_local_default ON)
else()
    set(_cgs_prefer_local_default OFF)
endif()
option(CGS_PREFER_LOCAL_KCENON "Prefer local sibling kcenon checkouts over find_package/FetchContent"
    ${_cgs_prefer_local_default})

# Pinned kcenon 2.0.0 commit SHAs (used for FetchContent fallback).
set(CGS_KCENON_COMMON_SHA     "2d42bb7a6fbf781061e8de2fe0bcafec13d9ef7a")
set(CGS_KCENON_THREAD_SHA     "912ee9acb80ec2fa45a090c9e77d1dfad2ef5ac3")
set(CGS_KCENON_CONTAINER_SHA  "9fa879b38492fc657449dcb93287296bf7696cd2")
set(CGS_KCENON_LOGGER_SHA     "2b770a6c4c68e77b8978a734e21f97a2fb38fdff")
set(CGS_KCENON_MONITORING_SHA "7d15a596f4aa5bb90492693c666b3a03f6486f87")
set(CGS_KCENON_DATABASE_SHA   "eb95289058ba10b647220239a5043a2a4aeec2ad")
set(CGS_KCENON_NETWORK_SHA    "341c1b068a685dc489b5a1fab3a3784e526195ff")

# Save top-level flags that subprojects may touch.
set(_cgs_saved_build_testing "${BUILD_TESTING}")
set(_cgs_saved_module_path "${CMAKE_MODULE_PATH}")
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)

# ── Third-party dependencies (without Conan) ──────────────────────────────

# yaml-cpp
find_package(yaml-cpp CONFIG QUIET)
if(NOT yaml-cpp_FOUND)
    find_package(yaml-cpp QUIET)
endif()
set(CGS_HAS_INTREE_DEPS FALSE)
if(NOT yaml-cpp_FOUND AND NOT TARGET yaml-cpp::yaml-cpp)
    set(CGS_HAS_INTREE_DEPS TRUE)
    message(STATUS "CGS: yaml-cpp not found via find_package; fetching 0.8.0 via FetchContent...")
    set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(YAML_CPP_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
    set(YAML_CPP_INSTALL OFF CACHE BOOL "" FORCE)
    # yaml-cpp 0.8.0 declares cmake_minimum_required < 3.5; set policy floor for CMake 4.x.
    set(_cgs_saved_policy_min "${CMAKE_POLICY_VERSION_MINIMUM}")
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
    FetchContent_Declare(
        yaml-cpp
        GIT_REPOSITORY https://github.com/jbeder/yaml-cpp.git
        GIT_TAG        0.8.0
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(yaml-cpp)
    if(_cgs_saved_policy_min)
        set(CMAKE_POLICY_VERSION_MINIMUM "${_cgs_saved_policy_min}")
    else()
        unset(CMAKE_POLICY_VERSION_MINIMUM)
    endif()
endif()
if(TARGET yaml-cpp AND NOT TARGET yaml-cpp::yaml-cpp)
    add_library(yaml-cpp::yaml-cpp ALIAS yaml-cpp)
endif()

# GoogleTest (for unit/integration/benchmark tests)
if(CGS_BUILD_TESTS OR CGS_BUILD_BENCHMARKS)
    find_package(GTest CONFIG QUIET)
    if(NOT GTest_FOUND)
        find_package(GTest QUIET)
    endif()
    if(NOT GTest_FOUND AND NOT TARGET GTest::gtest_main)
        message(STATUS "CGS: GTest not found via find_package; fetching v1.15.2 via FetchContent...")
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        set(BUILD_GMOCK ON CACHE BOOL "" FORCE)
        FetchContent_Declare(
            googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG        v1.15.2
            GIT_SHALLOW    TRUE
        )
        FetchContent_MakeAvailable(googletest)
    endif()
endif()

# ── Helper to resolve a kcenon repository via package / sibling / FetchContent ─
macro(_cgs_resolve_kcenon _name _env_var _sha _check_header _canonical_target)
    set(_cgs_resolved FALSE)

    if(NOT CGS_PREFER_LOCAL_KCENON AND NOT TARGET ${_canonical_target})
        find_package(${_name} CONFIG QUIET)
        if(${_name}_FOUND AND TARGET ${_canonical_target})
            message(STATUS "CGS: ${_name} resolved via find_package")
            set(_cgs_resolved TRUE)
        endif()
    endif()

    if(NOT _cgs_resolved AND NOT TARGET ${_canonical_target})
        set(_cgs_local_dir "")
        if(DEFINED ENV{${_env_var}} AND EXISTS "$ENV{${_env_var}}/${_check_header}")
            set(_cgs_local_dir "$ENV{${_env_var}}")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../${_name}/${_check_header}")
            get_filename_component(_cgs_local_dir "${CMAKE_CURRENT_SOURCE_DIR}/../${_name}" ABSOLUTE)
        endif()

        if(_cgs_local_dir)
            set(CGS_HAS_INTREE_DEPS TRUE)
            message(STATUS "CGS: ${_name} resolved from local sibling ${_cgs_local_dir}")
            set(_cgs_pre_mp "${CMAKE_MODULE_PATH}")
            add_subdirectory("${_cgs_local_dir}" "${CMAKE_BINARY_DIR}/_kcenon/${_name}")
            set(CMAKE_MODULE_PATH "${_cgs_pre_mp}")
            set(_cgs_resolved TRUE)
        endif()
    endif()

    if(NOT _cgs_resolved AND NOT TARGET ${_canonical_target})
        find_package(${_name} CONFIG QUIET)
        if(${_name}_FOUND AND TARGET ${_canonical_target})
            message(STATUS "CGS: ${_name} resolved via find_package")
            set(_cgs_resolved TRUE)
        endif()
    endif()

    if(NOT _cgs_resolved AND NOT TARGET ${_canonical_target})
        set(CGS_HAS_INTREE_DEPS TRUE)
        message(STATUS "CGS: ${_name} fetching pinned 2.0.0 commit ${_sha}...")
        set(_cgs_pre_mp "${CMAKE_MODULE_PATH}")
        FetchContent_Declare(
            ${_name}
            GIT_REPOSITORY https://github.com/kcenon/${_name}.git
            GIT_TAG        ${_sha}
        )
        FetchContent_MakeAvailable(${_name})
        set(CMAKE_MODULE_PATH "${_cgs_pre_mp}")
        set(_cgs_resolved TRUE)
    endif()
endmacro()

# Suppress subproject tests, samples, examples, docs, and coverage globally.
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_DOCUMENTATION OFF CACHE BOOL "" FORCE)
set(ENABLE_COVERAGE OFF CACHE BOOL "" FORCE)

message(STATUS "")
message(STATUS "================================================")
message(STATUS " CGS dependency resolution (7 kcenon 2.0.0 pkgs)")
message(STATUS "================================================")

# ── [1/7] common_system (Tier 0) ──────────────────────────────────────────
set(COMMON_HEADER_ONLY ON CACHE BOOL "" FORCE)
set(COMMON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(COMMON_BUILD_INTEGRATION_TESTS OFF CACHE BOOL "" FORCE)
set(COMMON_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_WITH_YAML_CPP ON CACHE BOOL "" FORCE)
_cgs_resolve_kcenon(
    common_system
    COMMON_SYSTEM_ROOT
    "${CGS_KCENON_COMMON_SHA}"
    "include/kcenon/common/patterns/result.h"
    kcenon::common_system
)
if(NOT TARGET kcenon::common_system AND TARGET common_system)
    add_library(kcenon::common_system ALIAS common_system)
endif()
if(NOT TARGET common_system::common_system AND TARGET common_system)
    add_library(common_system::common_system ALIAS common_system)
endif()

# ── [2/7] thread_system (Tier 1) ──────────────────────────────────────────
set(THREAD_BUILD_INTEGRATION_TESTS OFF CACHE BOOL "" FORCE)
set(THREAD_BUILD_ABI_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
_cgs_resolve_kcenon(
    thread_system
    THREAD_SYSTEM_ROOT
    "${CGS_KCENON_THREAD_SHA}"
    "include/kcenon/thread/core/thread_pool.h"
    thread_system::thread_system
)
# NOTE: Defer aliasing thread_system::thread_system until after network_system
# when built in-tree, because network_system unconditionally runs
# install(EXPORT network_system-targets) and rejects a non-exported in-tree
# thread_system target.

# ── [3/7] container_system (Tier 1) ───────────────────────────────────────
set(BUILD_CONTAINERSYSTEM_AS_SUBMODULE ON CACHE BOOL "" FORCE)
set(BUILD_CONTAINER_SAMPLES OFF CACHE BOOL "" FORCE)
set(CONTAINER_BUILD_INTEGRATION_TESTS OFF CACHE BOOL "" FORCE)
_cgs_resolve_kcenon(
    container_system
    CONTAINER_SYSTEM_ROOT
    "${CGS_KCENON_CONTAINER_SHA}"
    "include/kcenon/container/container.h"
    container_system::container_system
)
if(NOT TARGET container_system::container_system AND TARGET container_system)
    add_library(container_system::container_system ALIAS container_system)
endif()

# ── [4/7] logger_system (Tier 2) ──────────────────────────────────────────
set(LOGGER_BUILD_INTEGRATION_TESTS OFF CACHE BOOL "" FORCE)
_cgs_resolve_kcenon(
    logger_system
    LOGGER_SYSTEM_ROOT
    "${CGS_KCENON_LOGGER_SHA}"
    "include/kcenon/logger/core/logger.h"
    logger_system::logger_system
)
if(NOT TARGET logger_system::logger_system AND TARGET logger_system)
    add_library(logger_system::logger_system ALIAS logger_system)
endif()

# ── [5/7] monitoring_system (Tier 3) ──────────────────────────────────────
set(MONITORING_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(MONITORING_BUILD_INTEGRATION_TESTS OFF CACHE BOOL "" FORCE)
set(MONITORING_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
_cgs_resolve_kcenon(
    monitoring_system
    MONITORING_SYSTEM_ROOT
    "${CGS_KCENON_MONITORING_SHA}"
    "include/kcenon/monitoring/core/performance_monitor.h"
    monitoring_system::monitoring_system
)
if(NOT TARGET monitoring_system::monitoring_system AND TARGET monitoring_system)
    add_library(monitoring_system::monitoring_system ALIAS monitoring_system)
endif()

# ── [6/7] database_system (Tier 3; PostgreSQL + SQLite only) ──────────────
set(BUILD_DATABASE_SYSTEM_AS_SUBMODULE ON CACHE BOOL "" FORCE)
set(BUILD_WITH_COMMON_SYSTEM ON CACHE BOOL "" FORCE)
set(USE_UNIT_TEST OFF CACHE BOOL "" FORCE)
set(BUILD_DATABASE_SAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_DATABASE_EXAMPLES OFF CACHE BOOL "" FORCE)
set(DATABASE_BUILD_INTEGRATION_TESTS OFF CACHE BOOL "" FORCE)
set(DATABASE_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(BUILD_INTEGRATED_DATABASE OFF CACHE BOOL "" FORCE)
set(DATABASE_BUILD_MODULES OFF CACHE BOOL "" FORCE)
set(DATABASE_DISABLE_LEGACY_HEADERS ON CACHE BOOL "" FORCE)
set(USE_POSTGRESQL ON CACHE BOOL "" FORCE)
set(USE_SQLITE ON CACHE BOOL "" FORCE)
set(USE_THREAD_SYSTEM ON CACHE BOOL "" FORCE)
set(USE_CONTAINER_SYSTEM ON CACHE BOOL "" FORCE)
set(USE_MONITORING_SYSTEM ON CACHE BOOL "" FORCE)
# Strictly exclude experimental backends.
set(USE_MONGODB OFF CACHE BOOL "" FORCE)
set(USE_REDIS OFF CACHE BOOL "" FORCE)
_cgs_resolve_kcenon(
    database_system
    DATABASE_SYSTEM_ROOT
    "${CGS_KCENON_DATABASE_SHA}"
    "include/kcenon/database/database_manager.h"
    database_system::database_system
)
if(NOT TARGET database_system::database_system AND TARGET database)
    add_library(database_system::database_system ALIAS database)
endif()

# ── [7/7] network_system (Tier 4; Zero-Asio, OpenSSL 3.5+) ────────────────
set(KCENON_NETWORK_STRICT_DEPS OFF CACHE BOOL "" FORCE)
set(KCENON_NETWORK_ENABLE_TLS ON CACHE BOOL "" FORCE)
set(KCENON_NETWORK_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(KCENON_NETWORK_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(NETWORK_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(KCENON_NETWORK_ENABLE_COVERAGE OFF CACHE BOOL "" FORCE)
_cgs_resolve_kcenon(
    network_system
    NETWORK_SYSTEM_ROOT
    "${CGS_KCENON_NETWORK_SHA}"
    "include/kcenon/network/network_system.h"
    network_system::network_system
)
if(NOT TARGET thread_system::thread_system AND TARGET thread_system)
    add_library(thread_system::thread_system ALIAS thread_system)
endif()

# ── Restore top-level CMake state ─────────────────────────────────────────
set(BUILD_TESTING "${_cgs_saved_build_testing}" CACHE BOOL "" FORCE)
set(CMAKE_MODULE_PATH "${_cgs_saved_module_path}")

# Mark third-party and kcenon include directories as SYSTEM to keep CGS's
# strict -Werror flags focused on CGS translation units.
function(_cgs_mark_system_includes target)
    if(NOT TARGET ${target})
        return()
    endif()
    get_target_property(_aliased ${target} ALIASED_TARGET)
    if(_aliased)
        set(target "${_aliased}")
    endif()
    get_target_property(_dirs ${target} INTERFACE_INCLUDE_DIRECTORIES)
    if(_dirs)
        set_property(TARGET ${target} APPEND PROPERTY
            INTERFACE_SYSTEM_INCLUDE_DIRECTORIES ${_dirs})
    endif()
endfunction()

foreach(_cgs_ext_target
    yaml-cpp
    common_system
    thread_system
    container_system
    logger_system
    monitoring_system
    monitoring_system_interface
    database
    integrated_database
    kcenon_network_core
    kcenon_network
    kcenon_network_tls
    kcenon_network_http
    kcenon_network_ws
    kcenon_network_facade
    kcenon_network_http2
    kcenon_network_grpc
    kcenon_network_quic
    kcenon_network_http3
    kcenon_network_dtls
    kcenon_network_all
)
    _cgs_mark_system_includes(${_cgs_ext_target})
endforeach()

message(STATUS "")
message(STATUS "================================================")
message(STATUS " CGS 2.0.0 dependencies resolved (7 systems)")
message(STATUS "================================================")
message(STATUS "")
