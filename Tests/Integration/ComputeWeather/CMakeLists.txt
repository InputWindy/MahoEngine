# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeWeatherHostCases Host.cpp)
maho_configure_target(ComputeWeatherHostCases)
target_link_libraries(ComputeWeatherHostCases PRIVATE Maho::ComputeWeather)
add_test(NAME Compute.Weather COMMAND ComputeWeatherHostCases)

if(MAHO_TEST_EXTERNAL_PROVIDERS)
    add_executable(ComputeWeatherCases Device.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(ComputeWeatherCases)
    target_link_libraries(ComputeWeatherCases PRIVATE Maho::ComputeWeather Maho::Runtime
        Maho::GeometryRenderFeature Maho::GPUDrivenBackend Maho::GPUDrivenCascadeCasters
        Maho::CascadedShadowBackend Maho::RenderSceneGraphics Maho::RenderScene Maho::SpatialAccel Maho::VFS)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(ComputeWeatherCases PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(ComputeWeatherCases Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material RenderScene SpatialAccel)
    add_test(NAME Graphics.ComputeWeather COMMAND ComputeWeatherCases
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeWeatherCases>")
    set_tests_properties(Graphics.ComputeWeather PROPERTIES TIMEOUT 180 RESOURCE_LOCK GraphicsPC
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
endif()
