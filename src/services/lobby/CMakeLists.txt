# Lobby Service - Matchmaking, Party & Lobby Server (SDS-MOD-033)
add_library(cgs_service_lobby
    elo_calculator.cpp
    matchmaking_queue.cpp
    party_manager.cpp
    lobby_server.cpp
    lobby_grpc.cpp
    lobby_matchmaking_coordinator.cpp
)
target_link_libraries(cgs_service_lobby
    PUBLIC cgs_core cgs_service_runner cgs_service_game
)
add_library(cgs::service_lobby ALIAS cgs_service_lobby)

if(CGS_BUILD_SERVICES)
    add_executable(cgs_lobby_server main.cpp)
    target_link_libraries(cgs_lobby_server
        PRIVATE cgs_service_lobby cgs_service_runner
    )
endif()
