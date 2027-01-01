# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeDunes STATIC Private/Dunes.cpp)
add_library(Maho::ComputeDunes ALIAS ComputeDunes)
maho_configure_target(ComputeDunes)
target_include_directories(ComputeDunes PUBLIC Public)
target_link_libraries(ComputeDunes PRIVATE Maho::ComputeField)

add_library(ComputeDunesDust STATIC EXCLUDE_FROM_ALL Private/Dust.cpp)
add_library(Maho::ComputeDunesDust ALIAS ComputeDunesDust)
maho_configure_target(ComputeDunesDust)
target_link_libraries(ComputeDunesDust PUBLIC Maho::ComputeDunes PRIVATE Maho::ComputeParticles)

add_library(ComputeDunesAsset STATIC Private/Initial.cpp)
maho_configure_target(ComputeDunesAsset)
target_link_libraries(ComputeDunesAsset PUBLIC Maho::ComputeDunes Maho::ComputeAsset)

add_library(ComputeDunesRuntime STATIC Private/Runtime.cpp)
add_library(Maho::ComputeDunesRuntime ALIAS ComputeDunesRuntime)
maho_configure_target(ComputeDunesRuntime)
target_link_libraries(ComputeDunesRuntime PUBLIC Maho::ComputeDunes PRIVATE ComputeDunesAsset Maho::ComputeGraph)

if(NOT BUILD_TESTING OR MAHO_TEST_EXTERNAL_PROVIDERS OR MAHO_BUILD_COMPUTE_DUNES OR TARGET Maho::ComputeBakeGraph)
    add_library(ComputeDunesLoad STATIC Private/Load.cpp)
    add_library(Maho::ComputeDunesLoad ALIAS ComputeDunesLoad)
    maho_configure_target(ComputeDunesLoad)
    target_include_directories(ComputeDunesLoad PUBLIC PublicLoad)
    target_link_libraries(ComputeDunesLoad PUBLIC ComputeDunesAsset PRIVATE Maho::VFS)

    add_executable(ComputeDunesServer Private/Server.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(ComputeDunesServer)
    target_link_libraries(ComputeDunesServer PRIVATE Maho::ComputeDunesLoad Maho::ComputeDunesRuntime Maho::Runtime Maho::VFS)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(ComputeDunesServer PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(ComputeDunesServer Asset VFS)
endif()

if(TARGET Maho::ComputeBakeGraph)
    add_executable(ComputeDunesBake Private/Bake.cpp)
    maho_configure_target(ComputeDunesBake)
    target_link_libraries(ComputeDunesBake PRIVATE ComputeDunesAsset Maho::ComputeBakeGraph)
endif()

if(BUILD_TESTING)
    add_executable(ComputeDunesCases Private/Cases.cpp)
    maho_configure_target(ComputeDunesCases)
    target_link_libraries(ComputeDunesCases PRIVATE ComputeDunesAsset Maho::ComputeDunesDust Maho::ComputeDunesRuntime Maho::ComputeField)
    add_test(NAME Compute.Dunes COMMAND ComputeDunesCases)
    if(TARGET ComputeDunesBake)
        add_test(NAME Compute.DunesProcess COMMAND "${CMAKE_COMMAND}"
            "-DCOOK=$<TARGET_FILE:ComputeDunesBake>" "-DSERVER=$<TARGET_FILE:ComputeDunesServer>"
            "-DCLIENT=$<TARGET_FILE:ComputeDunesCases>"
            "-DROOT=${CMAKE_CURRENT_BINARY_DIR}" -P "${CMAKE_CURRENT_SOURCE_DIR}/RoundTrip.cmake")
        set_tests_properties(Compute.DunesProcess PROPERTIES TIMEOUT 90)
    endif()
    if(MAHO_TEST_EXTERNAL_PROVIDERS)
        add_subdirectory(Rendering)
        if(TARGET ComputeDunesBake AND TARGET ComputeDunesRendering)
            add_test(NAME Graphics.ComputeDunesBaked COMMAND "${CMAKE_COMMAND}"
                "-DCOOK=$<TARGET_FILE:ComputeDunesBake>" "-DSERVER=$<TARGET_FILE:ComputeDunesServer>"
                "-DGPU=$<TARGET_FILE:ComputeDunesRendering>" "-DROOT=${CMAKE_CURRENT_BINARY_DIR}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/RoundTrip.cmake"
                WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeDunesRendering>")
            set_tests_properties(Graphics.ComputeDunesBaked PROPERTIES TIMEOUT 180
                RESOURCE_LOCK GraphicsPC ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
        endif()
    endif()
endif()
