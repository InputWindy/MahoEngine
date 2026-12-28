# Copyright (c) 2026 Maho Engine contributors.
# A desktop presentation host. Headless replay keeps its own plugin manifest.
add_executable(MahoIslandPreview
    Private/Preview.cpp Private/PreviewWindow.cpp Private/EditorCamera.cpp Private/Scene.cpp
    "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoIslandPreview)
target_include_directories(MahoIslandPreview PRIVATE Public)
target_link_libraries(MahoIslandPreview PRIVATE
    Maho::Runtime Maho::Window Maho::Input Maho::GameplayFramework Maho::RenderComponent
    Maho::SceneComponent Maho::Script Maho::RenderScene Maho::RenderSceneGraphics
    Maho::PostProcessRenderFeature Maho::OutputRenderFeature Maho::TemporalRenderFeature
    Maho::GPUDrivenBackend Maho::GeometryRenderFeature Maho::HZBRenderFeature
    Maho::LightingRenderFeature Maho::SpatialAccel Maho::NanoMesh Maho::StreamingGPU
    Maho::VFS Maho::SurfaceCache Maho::VirtualShadowMap Maho::GPUDrivenShadowCasters
    Maho::VirtualShadowBackend)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoIslandPreview PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoIslandPreview Log Paths Config VFS Reflect Archive Window Input
    RHI ShaderCompiler RDG Material RenderScene SpatialAccel ECS Script)
# Keep the editable Lua source outside the executable. Refresh even on a
# script-only rebuild, also when the application starts outside the repository.
add_custom_target(MahoIslandCameraScript
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:MahoIslandPreview>/Island"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/Scripts/EditorCamera.lua"
            "$<TARGET_FILE_DIR:MahoIslandPreview>/Island/EditorCamera.lua"
    VERBATIM)
add_dependencies(MahoIslandPreview MahoIslandCameraScript)
if(BUILD_TESTING)
    add_test(NAME Graphics.IslandCamera COMMAND MahoIslandPreview --camera-test
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoIslandPreview>")
    set_tests_properties(Graphics.IslandCamera PROPERTIES TIMEOUT 20)
endif()
