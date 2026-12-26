# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoPhysicsTypes INTERFACE)
add_library(Maho::PhysicsTypes ALIAS MahoPhysicsTypes)
target_include_directories(MahoPhysicsTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Types")
target_compile_features(MahoPhysicsTypes INTERFACE cxx_std_20)

maho_add_gameplay_backend(Physics MahoPhysics Private Maho::Math Maho::PhysicsTypes)

maho_add_gameplay_component(Physics Maho::Math Maho::PhysicsTypes)

add_library(MahoPhysicsFeature STATIC EXCLUDE_FROM_ALL Private/PhysicsFeature.cpp)
add_library(Maho::PhysicsFeature ALIAS MahoPhysicsFeature)
maho_configure_target(MahoPhysicsFeature)
set_target_properties(MahoPhysicsFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoPhysicsFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoPhysicsFeature
    PUBLIC Maho::GameplayFramework Maho::PhysicsComponent Maho::Physics
    PRIVATE Maho::SceneComponent)
