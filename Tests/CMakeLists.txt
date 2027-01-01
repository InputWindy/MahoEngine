add_subdirectory(Integration)
if(MAHO_BUILD_SAMPLES AND NOT MAHO_APPLICATION_DIR AND TARGET MinimalApp)
    add_subdirectory(E2E)
endif()

# Configure in an isolated cache. No nested build touches the caller's Binaries.
if(NOT CMAKE_CROSSCOMPILING)
    add_test(NAME Build.ProviderSelection COMMAND "${CMAKE_COMMAND}"
        "-DSOURCE=${MAHO_ROOT}" "-DBINARY=${CMAKE_CURRENT_BINARY_DIR}/Providers"
        "-DGENERATOR=${CMAKE_GENERATOR}" "-DPLATFORM=${CMAKE_GENERATOR_PLATFORM}"
        "-DTOOLSET=${CMAKE_GENERATOR_TOOLSET}" "-DCONFIG=${MAHO_CONFIGURATION}"
        "-DTOOLCHAIN=${CMAKE_TOOLCHAIN_FILE}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/BuildProfiles/Verify.cmake")
    set_tests_properties(Build.ProviderSelection PROPERTIES TIMEOUT 180)
endif()

include(ComputeAcceptance.cmake)
