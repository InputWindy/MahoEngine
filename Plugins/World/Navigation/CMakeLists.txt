# Copyright (c) 2026 Maho Engine contributors.
# Interface contract for the parallel Navigation / Pathfinding mechanism (`Navigation` logical module).
add_library(MahoNavigationInterface INTERFACE)
add_library(Maho::Navigation ALIAS MahoNavigationInterface)
target_include_directories(MahoNavigationInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoNavigationInterface INTERFACE Maho::Core Maho::Math Maho::WorldTypes)
