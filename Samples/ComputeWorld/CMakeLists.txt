# Copyright (c) 2026 Maho Engine contributors.
# Also suitable as MAHO_APPLICATION_DIR with samples and tests disabled.
add_executable(ComputeWorldSample Main.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeWorldSample)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeWorldSample PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
target_link_libraries(ComputeWorldSample PRIVATE Maho::GameplayFramework Maho::ComputeCPU Maho::Runtime)
maho_link_plugins(ComputeWorldSample ECS)
if(BUILD_TESTING)
    add_test(NAME Compute.World COMMAND ComputeWorldSample
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeWorldSample>")
    set_tests_properties(Compute.World PROPERTIES TIMEOUT 45)
endif()
