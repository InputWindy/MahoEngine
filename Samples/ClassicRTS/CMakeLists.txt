# Copyright (c) 2026 Maho Engine contributors.
# ClassicRTS Game Template Sample (`Samples/ClassicRTS`).
# Demonstrates how a game project specializes Maho's symmetric, stage-free frameworks:
#   - `TGameplayFramework<ESpaceDimType::Space2_5D, ERTSGameType::ClassicRTS>`
#   - `TRenderFramework<ERTSRenderProfile::IsometricRTS>`
# wired together with `Window`, `Input`, `UI`, `UIRenderFeature`, and `Audio`.

# Build ClassicRTS as a standalone game-template executable without colliding with
# MinimalApp's single-app `maho_package` / `Assets` staging rules (`MAHO_APPLICATION_DIR`).
# When a developer selects `-DMAHO_APPLICATION_DIR=Samples/ClassicRTS`, `maho_add_application`
# is used automatically for full desktop/mobile packaging.
if(MAHO_APPLICATION_DIR)
    maho_add_application(NAME ClassicRTS
        SOURCES
            Source/Main.cpp
        IDENTIFIER org.maho.classicrts)
else()
    add_executable(ClassicRTS
        Source/Main.cpp
        "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(ClassicRTS)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(ClassicRTS PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    target_link_libraries(ClassicRTS PRIVATE Maho::Runtime)
endif()

target_include_directories(ClassicRTS PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Source")

target_link_libraries(ClassicRTS PRIVATE
    Maho::Log
    Maho::Paths
    Maho::Config
    Maho::VFS
    Maho::Script
    Maho::Window
    Maho::Input
    Maho::UI
    Maho::Audio
    Maho::RHI
    Maho::RDG
    Maho::ShaderCompiler
    Maho::RenderFramework
    Maho::UIRenderFeature
    Maho::ECS
    Maho::SpatialAccel
    Maho::GameplayFramework)

maho_link_plugins(ClassicRTS
    Log Paths Config VFS Script
    Window Input UI
    Audio
    ShaderCompiler RHI RDG UIRenderFeature
    ECS SpatialAccel)

# Stage Lua static catalog scripts (`Data/*.lua`) alongside ClassicRTS executable for both
# Development (dynamic) and Shipping (static) runs without hardcoding developer source paths.
add_custom_command(TARGET ClassicRTS POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/Data"
        "$<TARGET_FILE_DIR:ClassicRTS>/ClassicRTSData"
    COMMENT "Staging ClassicRTS Lua catalog scripts")
