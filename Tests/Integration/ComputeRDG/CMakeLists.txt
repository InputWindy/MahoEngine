# Copyright (c) 2026 Maho Engine contributors.
function(maho_add_water_case Target Source TestName)
    add_executable(${Target} ${Source} "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${Target})
    target_link_libraries(${Target} PRIVATE Maho::ComputeFieldRDG
        Maho::Runtime Maho::StreamingGPU Maho::RDG Maho::RHI Maho::ShaderCompiler)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${Target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(${Target} RDG RHI ShaderCompiler Log Config Paths ${ARGN})
    add_test(NAME ${TestName} COMMAND ${Target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${Target}>")
    set_tests_properties(${TestName} PROPERTIES TIMEOUT 90 ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
endfunction()

maho_add_water_case(ComputeRDGCases Cases.cpp Compute.RDG)
if(TARGET Maho::ComputeBakeOffline)
    maho_add_water_case(ComputeDeviceBakeCases DeviceBake.cpp Compute.DeviceBake VFS Asset)
    target_link_libraries(ComputeDeviceBakeCases PRIVATE Maho::ComputeAsset Maho::ComputeCPU Maho::VFS Maho::ComputeBakeOffline)
endif()
