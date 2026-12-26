# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoPhysicsTypes INTERFACE)
add_library(Maho::PhysicsTypes ALIAS MahoPhysicsTypes)
target_include_directories(MahoPhysicsTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Types")
target_compile_features(MahoPhysicsTypes INTERFACE cxx_std_20)

add_library(MahoPhysicsInterface INTERFACE)
add_library(Maho::Physics ALIAS MahoPhysicsInterface)
target_include_directories(MahoPhysicsInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoPhysicsInterface INTERFACE Maho::Core Maho::Math Maho::PhysicsTypes)

maho_add_plugin(NAME MahoPhysics MODULE Physics DEFAULT
                SOURCES Private/PhysicsModule.cpp Private/PhysicsWorld.cpp Private/PhysicsCollision.cpp
                PRIVATE_DEPS Maho::Physics)
