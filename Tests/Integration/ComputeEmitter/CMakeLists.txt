# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeEmitterCases Cases.cpp)
maho_configure_target(ComputeEmitterCases)
target_link_libraries(ComputeEmitterCases PRIVATE Maho::ComputeParticles Maho::ComputeGraph Maho::Asset)
add_test(NAME Compute.Emitter COMMAND ComputeEmitterCases)
set_tests_properties(Compute.Emitter PROPERTIES TIMEOUT 45)

if(MAHO_TEST_EXTERNAL_PROVIDERS OR TARGET Maho::ComputeBakeGraph)
    add_executable(ComputeEmitterReplay Replay.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(ComputeEmitterReplay)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(ComputeEmitterReplay PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    target_link_libraries(ComputeEmitterReplay PRIVATE Maho::ComputeParticles Maho::ComputeAsset
        Maho::Runtime Maho::VFS)
    maho_link_plugins(ComputeEmitterReplay Asset VFS)
endif()
if(TARGET Maho::ComputeBakeGraph)
    add_executable(ComputeEmitterBake Bake.cpp)
    maho_configure_target(ComputeEmitterBake)
    target_link_libraries(ComputeEmitterBake PRIVATE Maho::ComputeParticles Maho::ComputeBakeGraph)
    add_test(NAME Compute.EmitterProcess COMMAND "${CMAKE_COMMAND}"
        "-DCOOK=$<TARGET_FILE:ComputeEmitterBake>" "-DREAD=$<TARGET_FILE:ComputeEmitterReplay>"
        "-DROOT=${CMAKE_CURRENT_BINARY_DIR}" -P "${CMAKE_CURRENT_SOURCE_DIR}/RoundTrip.cmake")
    set_tests_properties(Compute.EmitterProcess PROPERTIES TIMEOUT 120)
endif()

if(MAHO_TEST_EXTERNAL_PROVIDERS)
    add_executable(ComputeEmitterDeviceCases Canvas.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(ComputeEmitterDeviceCases)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(ComputeEmitterDeviceCases PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    target_link_libraries(ComputeEmitterDeviceCases PRIVATE Maho::ComputeParticles Maho::Runtime Maho::Math
        Maho::RenderFramework Maho::SpriteRenderFeature Maho::OutputRenderFeature)
    maho_link_plugins(ComputeEmitterDeviceCases Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material)
    add_test(NAME Graphics.ComputeEmitter COMMAND ComputeEmitterDeviceCases
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeEmitterDeviceCases>")
    set_tests_properties(Graphics.ComputeEmitter PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
endif()
