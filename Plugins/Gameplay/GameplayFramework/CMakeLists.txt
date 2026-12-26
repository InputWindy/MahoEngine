# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoSimulationClock INTERFACE)
add_library(Maho::SimulationClock ALIAS MahoSimulationClock)
target_include_directories(MahoSimulationClock INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Types")
target_compile_features(MahoSimulationClock INTERFACE cxx_std_20)

# Compile-time world orchestration. Only ECS and the selected backends run as modules.
add_library(MahoGameplayFrameworkInterface INTERFACE)
add_library(Maho::GameplayFramework ALIAS MahoGameplayFrameworkInterface)
target_include_directories(MahoGameplayFrameworkInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoGameplayFrameworkInterface INTERFACE Maho::ECS Maho::Math Maho::SimulationClock)
