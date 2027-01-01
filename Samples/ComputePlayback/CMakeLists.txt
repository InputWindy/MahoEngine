# Copyright (c) 2026 Maho Engine contributors.
add_executable(MahoComputePlayback Private/Playback.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoComputePlayback)
target_link_libraries(MahoComputePlayback PRIVATE Maho::ComputeAsset Maho::ComputeCPU Maho::ComputeFieldBake Maho::VFS)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoComputePlayback PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoComputePlayback Asset VFS)
if(BUILD_TESTING AND TARGET MahoComputeBake)
    add_test(NAME Compute.BakeProcess COMMAND "${CMAKE_COMMAND}"
        "-DCOOK=$<TARGET_FILE:MahoComputeBake>" "-DPLAY=$<TARGET_FILE:MahoComputePlayback>"
        "-DROOT=${CMAKE_CURRENT_BINARY_DIR}" -P "${CMAKE_CURRENT_SOURCE_DIR}/RoundTrip.cmake")
    set_tests_properties(Compute.BakeProcess PROPERTIES TIMEOUT 45)
endif()
