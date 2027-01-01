# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeDunesRendering DunesRendering.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeDunesRendering)
target_link_libraries(ComputeDunesRendering PRIVATE Maho::ComputeDunesDust Maho::ComputeDunesLoad Maho::Runtime Maho::VFS
    Maho::GeometryRenderFeature Maho::GPUDrivenBackend Maho::RenderSceneGraphics
    Maho::RenderScene Maho::SpatialAccel Maho::CascadedShadowBackend Maho::GPUDrivenCascadeCasters
    Maho::GPUDrivenShadowCasters Maho::VirtualShadowMap Maho::VirtualShadowSampling)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeDunesRendering PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(ComputeDunesRendering Log Paths Config VFS Reflect Archive Asset RHI ShaderCompiler RDG Material RenderScene SpatialAccel)
add_test(NAME Graphics.ComputeDunes COMMAND ComputeDunesRendering
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeDunesRendering>")
set_tests_properties(Graphics.ComputeDunes PROPERTIES TIMEOUT 140 RESOURCE_LOCK GraphicsPC
    ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")

add_executable(ComputeDunesResident Resident.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeDunesResident)
target_link_libraries(ComputeDunesResident PRIVATE Maho::ComputeDunesRuntime Maho::ComputeRDG Maho::StreamingGPU
    Maho::Runtime Maho::VFS Maho::GeometryRenderFeature Maho::GPUDrivenBackend Maho::RenderSceneGraphics
    Maho::RenderScene Maho::SpatialAccel)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeDunesResident PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(ComputeDunesResident Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material RenderScene SpatialAccel)
add_test(NAME Graphics.ComputeDunesResident COMMAND ComputeDunesResident
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeDunesResident>")
add_test(NAME Graphics.ComputeDunesResidentStress COMMAND ComputeDunesResident --stress
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeDunesResident>")
set_tests_properties(Graphics.ComputeDunesResident Graphics.ComputeDunesResidentStress
    PROPERTIES TIMEOUT 180 RESOURCE_LOCK GraphicsPC
    ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
