# Copyright (c) 2026 Maho Engine contributors.
# Pure header-only Gameplay Framework assembly scaffold (`FGameplayFramework<Dim, GameType>`).
# Links ONLY INTERFACE headers — zero plugin implementations are forced onto any project's link line.
# Projects declare only the plugins their specialization actually uses via `maho_link_plugins(...)`.
add_library(MahoGameplayFrameworkInterface INTERFACE)
add_library(Maho::GameplayFramework ALIAS MahoGameplayFrameworkInterface)
target_include_directories(MahoGameplayFrameworkInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoGameplayFrameworkInterface INTERFACE
    Maho::Core
    Maho::Runtime
    Maho::Math
    Maho::WorldTypes
    Maho::Asset
    Maho::ECS
    Maho::Scene
    Maho::SpatialAccel
    Maho::WorldPartition
    Maho::SpatialLease
    Maho::Physics
    Maho::Navigation
    Maho::AI
    Maho::Animation)
target_compile_features(MahoGameplayFrameworkInterface INTERFACE cxx_std_20)
