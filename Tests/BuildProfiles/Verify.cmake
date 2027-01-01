# The standalone executable has a private output directory and no provider.
set(command "${CMAKE_COMMAND}" -S "${SOURCE}" -B "${BINARY}" -G "${GENERATOR}"
    "-DMAHO_CONFIGURATION=${CONFIG}" "-DMAHO_APPLICATION_DIR=${CMAKE_CURRENT_LIST_DIR}"
    -DBUILD_TESTING=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Vulkan=ON -DCMAKE_DISABLE_FIND_PACKAGE_Protobuf=ON
    -DMAHO_OUTPUT_IN_BUILD_TREE=ON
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

# Compiling and running catches link-time dependencies hidden by EXCLUDE_FROM_ALL.
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${BINARY}" --config "${CONFIG}"
                        --target RunComputeStandalone
                RESULT_VARIABLE result OUTPUT_VARIABLE log ERROR_VARIABLE errors)
if(NOT result STREQUAL "0" OR NOT log MATCHES "ComputeStandalone PASS square=49")
    message(FATAL_ERROR "Standalone computation failed:\n${log}\n${errors}")
endif()
message(STATUS "ComputeStandalone passed in isolated provider profile")

if(WIN32 OR CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${BINARY}" --config "${CONFIG}"
                            --target MinimalApp_assets COMMAND_ERROR_IS_FATAL ANY)
    file(GLOB_RECURSE staged "${BINARY}/Binaries/hello.txt")
    list(LENGTH staged copies)
    if(NOT copies EQUAL 1)
        message(FATAL_ERROR "Expected one isolated asset tree, got '${staged}'")
    endif()
    file(SHA256 "${staged}" actual)
    file(SHA256 "${SOURCE}/Samples/MinimalApp/Assets/hello.txt" expected)
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "Staged resource does not match the selected project")
    endif()
endif()
