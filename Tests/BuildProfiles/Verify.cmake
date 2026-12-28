# The nested build only configures. Existing E2E and integration tests
# exercise these contracts at runtime in both desktop link modes.
set(command "${CMAKE_COMMAND}" -S "${SOURCE}" -B "${BINARY}" -G "${GENERATOR}"
    "-DMAHO_CONFIGURATION=${CONFIG}" "-DMAHO_APPLICATION_DIR=${CMAKE_CURRENT_LIST_DIR}"
    -DBUILD_TESTING=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Vulkan=ON -DCMAKE_DISABLE_FIND_PACKAGE_Protobuf=ON
    -DFETCHCONTENT_FULLY_DISCONNECTED=ON "-DMAHO_DEPS_CACHE_DIR=${BINARY}/empty")
if(PLATFORM)
    list(APPEND command -A "${PLATFORM}")
endif()
if(TOOLSET)
    list(APPEND command -T "${TOOLSET}")
endif()
if(TOOLCHAIN)
    list(APPEND command "-DCMAKE_TOOLCHAIN_FILE=${TOOLCHAIN}")
endif()

# The same cache must respond to changes in host manifests. A missing
# backend must fail on selection, never on public-interface consumption.
foreach(request IN ITEMS None RHI ShaderCompiler None)
    execute_process(COMMAND ${command} "-DREQUEST=${request}"
        RESULT_VARIABLE result OUTPUT_VARIABLE log ERROR_VARIABLE errors)
    if(request STREQUAL "None")
        if(NOT result EQUAL 0)
            message(FATAL_ERROR "Provider-free configure failed:\n${log}\n${errors}")
        endif()
    elseif(result EQUAL 0 OR NOT errors MATCHES "CMAKE_DISABLE_FIND_PACKAGE_Vulkan"
           OR NOT errors MATCHES "Plugins/Graphics/${request}/CMakeLists.txt")
        message(FATAL_ERROR "Expected an unavailable ${request} diagnostic:\n${log}\n${errors}")
    endif()
endforeach()
