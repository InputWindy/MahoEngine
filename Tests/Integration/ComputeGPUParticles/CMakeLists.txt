# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeGPUParticleCases Cases.cpp Fixture.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeGPUParticleCases)
target_link_libraries(ComputeGPUParticleCases PRIVATE Maho::ComputeParticlesRDG
    Maho::Runtime Maho::StreamingGPU Maho::RDG Maho::RHI Maho::ShaderCompiler)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeGPUParticleCases PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(ComputeGPUParticleCases RDG RHI ShaderCompiler Log Config Paths)
add_test(NAME Compute.GPUParticles COMMAND ComputeGPUParticleCases WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeGPUParticleCases>")
set_tests_properties(Compute.GPUParticles PROPERTIES TIMEOUT 90 ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
