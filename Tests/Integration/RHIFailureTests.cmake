add_executable(MahoRHIFailureTests RHIFailureTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoRHIFailureTests)
target_link_libraries(MahoRHIFailureTests PRIVATE Maho::Runtime Maho::RHI)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoRHIFailureTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoRHIFailureTests RHI Config Paths Log OVERRIDES RHI=MahoRHIFaultTest)
foreach(point IN ITEMS Fence Submit Partial Idle)
    add_test(NAME Integration.RHIFailure.${point} COMMAND MahoRHIFailureTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRHIFailureTests>")
    set_tests_properties(Integration.RHIFailure.${point} PROPERTIES
        TIMEOUT 45 ENVIRONMENT "MAHO_TEST_RHI_FAILURE=${point}" SKIP_RETURN_CODE 77)
endforeach()
