# Copyright (c) 2026 Maho Engine contributors.
# Pure header-only shared vocabulary for all parallel Gameplay / World mechanisms.
# Zero plugin dependencies: every mechanism depends downward on Core + Math + WorldTypes only.
add_library(MahoWorldTypesInterface INTERFACE)
add_library(Maho::WorldTypes ALIAS MahoWorldTypesInterface)
target_include_directories(MahoWorldTypesInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoWorldTypesInterface INTERFACE Maho::Core Maho::Math)
target_compile_features(MahoWorldTypesInterface INTERFACE cxx_std_20)
