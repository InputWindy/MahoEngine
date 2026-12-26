# Copyright (c) 2026 Maho Engine contributors.
foreach(backend IN ITEMS SpatialAccel SpatialLease WorldPartition)
    add_subdirectory(Backends/${backend})
endforeach()
maho_add_gameplay_component(Scene Maho::EntityTypes Maho::Math)

# Opt-in Gameplay feature compiled into its consumer. No module, factory or service.
add_library(MahoWorldOriginTracker INTERFACE)
add_library(Maho::WorldOriginTracker ALIAS MahoWorldOriginTracker)
target_include_directories(MahoWorldOriginTracker INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoWorldOriginTracker INTERFACE Maho::SceneComponent)

add_library(MahoSceneSpatialBridge INTERFACE)
add_library(Maho::SceneSpatialBridge ALIAS MahoSceneSpatialBridge)
target_include_directories(MahoSceneSpatialBridge INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSceneSpatialBridge INTERFACE Maho::ECS Maho::SpatialAccel)

add_library(MahoSceneFeature STATIC EXCLUDE_FROM_ALL Private/SceneFeature.cpp)
add_library(Maho::SceneFeature ALIAS MahoSceneFeature)
maho_configure_target(MahoSceneFeature)
set_target_properties(MahoSceneFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoSceneFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSceneFeature PUBLIC Maho::GameplayFramework Maho::SceneComponent
    Maho::WorldOriginTracker Maho::SceneSpatialBridge Maho::WorldPartition Maho::SpatialLease)
