# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeDeformCases DeformCases.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeDeformCases)
target_link_libraries(ComputeDeformCases PRIVATE Maho::ComputeExpression Maho::Runtime
    Maho::GeometryRenderFeature Maho::GPUDrivenBackend Maho::GPUDrivenCascadeCasters
    Maho::CascadedShadowBackend Maho::RenderSceneGraphics Maho::RenderScene Maho::SpatialAccel Maho::VFS)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeDeformCases PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(ComputeDeformCases Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material RenderScene SpatialAccel)
add_test(NAME Graphics.ComputeDeform COMMAND ComputeDeformCases
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeDeformCases>")
set_tests_properties(Graphics.ComputeDeform PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
    ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
