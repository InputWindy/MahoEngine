# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeTypes INTERFACE)
add_library(Maho::ComputeTypes ALIAS ComputeTypes)
target_include_directories(ComputeTypes INTERFACE Public/Types)
target_compile_features(ComputeTypes INTERFACE cxx_std_20)

add_library(ComputeGraph STATIC Private/Run.cpp Private/Plan.cpp)
add_library(Maho::ComputeGraph ALIAS ComputeGraph)
maho_configure_target(ComputeGraph)
target_include_directories(ComputeGraph PUBLIC Public)
target_link_libraries(ComputeGraph PUBLIC Maho::ComputeTypes)

add_library(ComputeCPU STATIC Private/CPU/Batch.cpp)
add_library(Maho::ComputeCPU ALIAS ComputeCPU)
maho_configure_target(ComputeCPU)
target_include_directories(ComputeCPU PUBLIC Public/CPU)
target_link_libraries(ComputeCPU PUBLIC Maho::ComputeGraph Maho::Runtime)

add_subdirectory(Field)
add_subdirectory(Particles)
add_subdirectory(Device)
add_library(Maho::ComputeRDG ALIAS ComputeRDG)
add_subdirectory(Asset)
add_subdirectory(Rendering)
