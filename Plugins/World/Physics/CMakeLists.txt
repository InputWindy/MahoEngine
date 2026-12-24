# Copyright (c) 2026 Maho Engine contributors.
# Interface contract for the parallel Physics mechanism (`Physics` logical module).
# Default/project implementations will plug into this contract without changing GameplayFramework.
add_library(MahoPhysicsInterface INTERFACE)
add_library(Maho::Physics ALIAS MahoPhysicsInterface)
target_include_directories(MahoPhysicsInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoPhysicsInterface INTERFACE Maho::Core Maho::Math Maho::WorldTypes)
