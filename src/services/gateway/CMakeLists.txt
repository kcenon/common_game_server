# Gateway Service - Server, Session Manager, Token Bucket, Route Table,
# Network Runtime (SDS-MOD-041)
add_library(cgs_service_gateway
    token_bucket.cpp
    route_table.cpp
    game_node_router.cpp
    gateway_session_manager.cpp
    gateway_server.cpp
    gateway_network_runtime.cpp
)
target_link_libraries(cgs_service_gateway
    PUBLIC cgs_core
    PUBLIC cgs_foundation_network
    PUBLIC cgs_service_runner
    PUBLIC cgs_service_auth
    PUBLIC cgs_service_lobby
    PUBLIC cgs_service_game
    PRIVATE thread_system::thread_system
)
add_library(cgs::service_gateway ALIAS cgs_service_gateway)

if(CGS_BUILD_SERVICES)
    add_executable(cgs_gateway_server main.cpp)
    target_link_libraries(cgs_gateway_server
        PRIVATE cgs_service_gateway
    )
endif()
