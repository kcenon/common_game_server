# Foundation Container Adapter (SDS-MOD-007)
add_library(cgs_foundation_container
    game_serializer.cpp
)
target_link_libraries(cgs_foundation_container
    PUBLIC cgs_core container_system::container_system yaml-cpp::yaml-cpp
)
add_library(cgs::foundation_container ALIAS cgs_foundation_container)
