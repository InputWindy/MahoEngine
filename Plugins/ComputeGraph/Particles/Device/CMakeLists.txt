# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeParticlesRDG STATIC Private/Columns.cpp)
add_library(Maho::ComputeParticlesRDG ALIAS ComputeParticlesRDG)
maho_configure_target(ComputeParticlesRDG)
target_include_directories(ComputeParticlesRDG PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(ComputeParticlesRDG PUBLIC Maho::ComputeParticles Maho::ComputeGraph ComputeRDG)
