# Copyright (c) 2026 Maho Engine contributors.
# Only the headless conformance executable links the desktop compiler.
if(MAHO_TEST_EXTERNAL_PROVIDERS AND MAHO_ASSET_MATERIALX AND TARGET Maho::AssetCompiler
    AND TARGET Maho::GeometryRenderFeature)
    add_executable(MahoMaterialXRenderTests MaterialXRenderTests.cpp
        "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoMaterialXRenderTests)
    target_link_libraries(MahoMaterialXRenderTests PRIVATE
        Maho::Runtime Maho::AssetCompiler Maho::SurfaceAsset Maho::VFS Maho::RenderScene Maho::GPUDrivenBackend
        Maho::GeometryRenderFeature Maho::PostProcessRenderFeature Maho::OutputRenderFeature)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoMaterialXRenderTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoMaterialXRenderTests Log Paths Config VFS Asset Reflect Archive RHI ShaderCompiler RDG Material RenderScene SpatialAccel)
    add_test(NAME Graphics.MaterialX COMMAND MahoMaterialXRenderTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoMaterialXRenderTests>")
    set_tests_properties(Graphics.MaterialX PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
endif()
