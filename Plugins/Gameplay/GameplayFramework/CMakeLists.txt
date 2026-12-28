# Copyright (c) 2026 Maho Engine contributors.
# Ordinary cross-language values are usable without ECS, a VM or a transport.
add_library(MahoGameplayValues INTERFACE)
add_library(Maho::GameplayValues ALIAS MahoGameplayValues)
target_include_directories(MahoGameplayValues INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Values")
target_compile_features(MahoGameplayValues INTERFACE cxx_std_20)

add_library(MahoGameplaySchema STATIC EXCLUDE_FROM_ALL Private/GameplaySchema.cpp)
add_library(Maho::GameplaySchema ALIAS MahoGameplaySchema)
maho_configure_target(MahoGameplaySchema)
set_target_properties(MahoGameplaySchema PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoGameplaySchema PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public/Schema")
target_link_libraries(MahoGameplaySchema PUBLIC Maho::GameplayValues Maho::ECS Maho::AssetTypes)

add_library(MahoSimulationClock INTERFACE)
add_library(Maho::SimulationClock ALIAS MahoSimulationClock)
target_include_directories(MahoSimulationClock INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Types")
target_compile_features(MahoSimulationClock INTERFACE cxx_std_20)

# Compile-time world orchestration. Only ECS and the selected backends run as modules.
add_library(MahoGameplayFrameworkInterface INTERFACE)
add_library(Maho::GameplayFramework ALIAS MahoGameplayFrameworkInterface)
target_include_directories(MahoGameplayFrameworkInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoGameplayFrameworkInterface INTERFACE Maho::ECS Maho::Math Maho::SimulationClock)
