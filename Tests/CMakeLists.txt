add_subdirectory(Integration)
if(MAHO_BUILD_SAMPLES AND NOT MAHO_APPLICATION_DIR AND TARGET MinimalApp)
    add_subdirectory(E2E)
endif()
