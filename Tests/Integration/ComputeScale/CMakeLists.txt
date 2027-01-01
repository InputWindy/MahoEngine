# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeScaleCases Scale.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeScaleCases)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeScaleCases PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
target_link_libraries(ComputeScaleCases PRIVATE Maho::Runtime Maho::GPUDrivenBackend
    Maho::GeometryRenderFeature Maho::RenderScene Maho::RenderSceneGraphics
    Maho::PostProcessRenderFeature Maho::OutputRenderFeature)
maho_link_plugins(ComputeScaleCases Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material RenderScene SpatialAccel)
add_test(NAME Graphics.ComputeScale COMMAND ComputeScaleCases WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeScaleCases>")
set_tests_properties(Graphics.ComputeScale PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
    ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
