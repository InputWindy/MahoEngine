# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeCanvasCases Cases.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeCanvasCases)
target_link_libraries(ComputeCanvasCases PRIVATE ComputeSparks Maho::Runtime Maho::Math
    Maho::RenderFramework Maho::SpriteRenderFeature Maho::OutputRenderFeature)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeCanvasCases PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(ComputeCanvasCases Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material)
add_test(NAME Graphics.ComputeCanvas COMMAND ComputeCanvasCases
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeCanvasCases>")
set_tests_properties(Graphics.ComputeCanvas PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
    ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
