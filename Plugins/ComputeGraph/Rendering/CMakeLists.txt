# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeRendering INTERFACE)
add_library(Maho::ComputeRendering ALIAS ComputeRendering)
target_include_directories(ComputeRendering INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_compile_features(ComputeRendering INTERFACE cxx_std_20)
target_link_libraries(ComputeRendering INTERFACE Maho::ComputeParticlesRDG Maho::GPUDrivenTypes Maho::RenderFramework)
