# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoPhysicsComponent INTERFACE)
add_library(Maho::PhysicsComponent ALIAS MahoPhysicsComponent)
target_include_directories(MahoPhysicsComponent INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoPhysicsComponent INTERFACE Maho::Physics)
target_compile_features(MahoPhysicsComponent INTERFACE cxx_std_20)
