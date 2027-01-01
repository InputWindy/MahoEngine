# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeParticles INTERFACE)
add_library(Maho::ComputeParticles ALIAS ComputeParticles)
target_include_directories(ComputeParticles INTERFACE Public)
target_compile_features(ComputeParticles INTERFACE cxx_std_20)
add_subdirectory(Device)
