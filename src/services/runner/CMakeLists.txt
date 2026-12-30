# Service Runner - shared entry-point utilities (bootstrap/signal handling,
# config loading, health server, inter-service gRPC transport, persistence)
find_package(OpenSSL 3.5 REQUIRED)

add_library(cgs_service_runner STATIC
    service_runner.cpp
    json_util.cpp
    health_server.cpp
    service_rpc.cpp
    write_ahead_log.cpp
    snapshot_manager.cpp
    persistence_manager.cpp
)
target_link_libraries(cgs_service_runner
    PUBLIC cgs_core
    PUBLIC cgs_foundation_common
    PUBLIC cgs_foundation_logger
    PUBLIC cgs_foundation_monitoring
    PUBLIC cgs_foundation_container
    PRIVATE network_system::network_system
    PRIVATE OpenSSL::Crypto
)
add_library(cgs::service_runner ALIAS cgs_service_runner)
