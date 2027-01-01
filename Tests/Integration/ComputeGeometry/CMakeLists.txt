# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeGeometryCases GeometryCases.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeGeometryCases)
target_link_libraries(ComputeGeometryCases PRIVATE Maho::ComputeGraph Maho::ComputeRendering Maho::Runtime
    Maho::GeometryRenderFeature Maho::GPUDrivenBackend Maho::RenderSceneGraphics
    Maho::RenderScene Maho::SpatialAccel Maho::VFS)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeGeometryCases PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(ComputeGeometryCases Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material RenderScene SpatialAccel)
add_test(NAME Graphics.ComputeGeometry COMMAND ComputeGeometryCases
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeGeometryCases>")
set_tests_properties(Graphics.ComputeGeometry PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
    ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")

add_executable(ComputeParticleDrawCases ParticleDraw.cpp ../ComputeGPUParticles/Fixture.cpp
    "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeParticleDrawCases)
target_link_libraries(ComputeParticleDrawCases PRIVATE Maho::ComputeRendering Maho::Runtime
    Maho::GeometryRenderFeature Maho::GPUDrivenBackend Maho::RenderSceneGraphics
    Maho::RenderScene Maho::SpatialAccel Maho::VFS)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeParticleDrawCases PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(ComputeParticleDrawCases Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material RenderScene SpatialAccel)
add_test(NAME Graphics.ComputeParticleDraw COMMAND ComputeParticleDrawCases
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeParticleDrawCases>")
set_tests_properties(Graphics.ComputeParticleDraw PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
    ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
