add_executable(MahoRHIFailureTests RHIFailureTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoRHIFailureTests)
target_link_libraries(MahoRHIFailureTests PRIVATE Maho::Runtime Maho::RHI Maho::RDG Maho::Window)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoRHIFailureTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoRHIFailureTests RDG RHI Window Config Paths Log OVERRIDES RHI=MahoRHIFaultTest)
foreach(point IN ITEMS Fence Submit Partial Present AttachSyncException AttachWatchException Idle InitResources InitException TextureException)
    add_test(NAME Integration.RHIFailure.${point} COMMAND MahoRHIFailureTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRHIFailureTests>")
    set_tests_properties(Integration.RHIFailure.${point} PROPERTIES
        TIMEOUT 45 ENVIRONMENT "MAHO_TEST_RHI_FAILURE=${point}" SKIP_RETURN_CODE 77)
endforeach()
add_test(NAME Integration.RHIFailure.GraphPartial COMMAND MahoRHIFailureTests
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRHIFailureTests>")
set_tests_properties(Integration.RHIFailure.GraphPartial PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77
    ENVIRONMENT "MAHO_TEST_RHI_FAILURE=Partial;MAHO_TEST_RDG_FAULT=1")
add_test(NAME Integration.RHIFailure.GraphUpload COMMAND MahoRHIFailureTests
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRHIFailureTests>")
set_tests_properties(Integration.RHIFailure.GraphUpload PROPERTIES
    TIMEOUT 45 ENVIRONMENT "MAHO_TEST_RHI_FAILURE=UploadBuffer")

add_executable(MahoRHIStopTests RHIStopTests.cpp)
maho_configure_target(MahoRHIStopTests)
target_link_libraries(MahoRHIStopTests PRIVATE Maho::Runtime Maho::RHI)
maho_link_plugins(MahoRHIStopTests RHI Config Paths Log)
add_test(NAME Integration.RHIStop COMMAND MahoRHIStopTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRHIStopTests>")
set_tests_properties(Integration.RHIStop PROPERTIES TIMEOUT 45)

# Only the parameter upload probe runs in this host. Production Material uses
# the same IRHI interface with a single injected, recoverable upload failure.
add_executable(MahoMaterialUploadRetryTests MaterialTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoMaterialUploadRetryTests)
target_compile_definitions(MahoMaterialUploadRetryTests PRIVATE MAHO_TEST_MATERIAL_UPLOAD_RETRY=1)
target_link_libraries(MahoMaterialUploadRetryTests PRIVATE Maho::Runtime Maho::Material Maho::RHI)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoMaterialUploadRetryTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoMaterialUploadRetryTests RHI Config Paths Log Material OVERRIDES RHI=MahoRHIFaultTest)
add_test(NAME Integration.RHIFailure.UploadBuffer COMMAND MahoMaterialUploadRetryTests
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoMaterialUploadRetryTests>")
set_tests_properties(Integration.RHIFailure.UploadBuffer PROPERTIES
    TIMEOUT 45 ENVIRONMENT "MAHO_TEST_RHI_FAILURE=UploadBuffer")

add_executable(MahoRHIValidationTests RHIValidationTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoRHIValidationTests)
target_link_libraries(MahoRHIValidationTests PRIVATE Maho::Runtime Maho::Config Maho::Window Maho::RHI Maho::ShaderCompiler)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoRHIValidationTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoRHIValidationTests ShaderCompiler RHI Window Config Paths Log)
add_test(NAME Integration.RHIValidation COMMAND MahoRHIValidationTests
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRHIValidationTests>")
set_tests_properties(Integration.RHIValidation PROPERTIES TIMEOUT 60
    ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
