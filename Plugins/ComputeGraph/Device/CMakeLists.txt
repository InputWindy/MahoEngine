# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeRDG STATIC Private/Record.cpp)
maho_configure_target(ComputeRDG)
target_include_directories(ComputeRDG PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(ComputeRDG PUBLIC Maho::RDG)

add_library(ComputeFieldRDG STATIC Field/Private/Water.cpp)
add_library(Maho::ComputeFieldRDG ALIAS ComputeFieldRDG)
maho_configure_target(ComputeFieldRDG)
target_include_directories(ComputeFieldRDG PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Field/Public")
target_link_libraries(ComputeFieldRDG PUBLIC Maho::ComputeGraph Maho::ComputeField ComputeRDG)
