# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoPhysicsInterface INTERFACE)
add_library(Maho::Physics ALIAS MahoPhysicsInterface)
target_include_directories(MahoPhysicsInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoPhysicsInterface INTERFACE Maho::Core Maho::Math Maho::WorldTypes)

maho_add_plugin(NAME MahoPhysics MODULE Physics DEFAULT
                SOURCES Private/PhysicsModule.cpp Private/PhysicsWorld.cpp Private/PhysicsCollision.cpp
                PRIVATE_DEPS Maho::Physics)
