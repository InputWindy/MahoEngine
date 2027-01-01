# Copyright (c) 2026 Maho Engine contributors.
if(TARGET ComputeSparkSnapshot AND TARGET Maho::ComputeBakeData)
    add_executable(ComputeSparkBakeCases Cases.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(ComputeSparkBakeCases)
    target_link_libraries(ComputeSparkBakeCases PRIVATE Maho::Runtime Maho::VFS ComputeSparkSnapshot Maho::ComputeBakeGraph Maho::ComputeAsset)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(ComputeSparkBakeCases PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(ComputeSparkBakeCases VFS Asset)
    add_test(NAME Compute.SparkBake COMMAND ComputeSparkBakeCases
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeSparkBakeCases>")
    set_tests_properties(Compute.SparkBake PROPERTIES TIMEOUT 120)
endif()
