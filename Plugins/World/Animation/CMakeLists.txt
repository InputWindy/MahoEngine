# Copyright (c) 2026 Maho Engine contributors.
# Interface contract for the parallel Animation mechanism (`Animation` logical module).
add_library(MahoAnimationInterface INTERFACE)
add_library(Maho::Animation ALIAS MahoAnimationInterface)
target_include_directories(MahoAnimationInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAnimationInterface INTERFACE Maho::Core Maho::Math Maho::WorldTypes)
