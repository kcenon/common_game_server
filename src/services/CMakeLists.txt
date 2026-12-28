# Layer 3: Services
# Shared entry-point & inter-service RPC utilities first (all services link against runner)
add_subdirectory(runner)

add_subdirectory(auth)
add_subdirectory(game)
add_subdirectory(lobby)
add_subdirectory(dbproxy)
add_subdirectory(gateway)
