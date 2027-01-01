# Copyright (c) 2026 Maho Engine contributors.
# Explicit offline build of the shaderc bundled with NDK r27. The desktop
# compiler and hosts without ShaderCompiler never need this step.
cmake_minimum_required(VERSION 3.25)
if(NOT ABI MATCHES "^(arm64-v8a|x86_64)$" OR NOT OUTPUT)
    message(FATAL_ERROR "Pass -DABI=arm64-v8a or x86_64 and -DOUTPUT=<build directory>")
endif()
file(TO_CMAKE_PATH "$ENV{ANDROID_NDK_HOME}" ndk)
if(NOT ndk)
    file(TO_CMAKE_PATH "$ENV{ANDROID_HOME}/ndk/27.2.12479018" ndk)
endif()
set(src "${ndk}/sources/third_party/shaderc")
if(NOT EXISTS "${src}/Android.mk")
    message(FATAL_ERROR "Select an NDK with sources/third_party/shaderc (tested with 27.2.12479018)")
endif()
if(NOT DEFINED JOBS)
    set(JOBS 4)
endif()
if(NOT JOBS MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "JOBS must be a positive integer")
endif()
cmake_path(ABSOLUTE_PATH OUTPUT NORMALIZE)
if("${ndk};${OUTPUT}" MATCHES " ")
    message(FATAL_ERROR "ndk-build needs paths without spaces")
endif()
find_program(make NAMES ndk-build.cmd ndk-build PATHS "${ndk}" NO_DEFAULT_PATH REQUIRED)
file(GLOB bins "${ndk}/toolchains/llvm/prebuilt/*/bin")
find_program(ar llvm-ar PATHS ${bins} NO_DEFAULT_PATH REQUIRED)
find_program(strip llvm-strip PATHS ${bins} NO_DEFAULT_PATH REQUIRED)
set(out "${OUTPUT}/${ABI}")
set(work "${out}/build")
file(MAKE_DIRECTORY "${work}")
set(parts glslang OGLCompiler OSDependent shaderc shaderc_util SPIRV HLSL SPIRV-Tools SPIRV-Tools-opt)
execute_process(COMMAND "${make}" "-j${JOBS}" "NDK_PROJECT_PATH=${work}"
    "APP_BUILD_SCRIPT=${src}/Android.mk" "NDK_OUT=${work}/obj" "NDK_LIBS_OUT=${work}/lib"
    "APP_ABI=${ABI}" APP_STL=c++_static APP_PLATFORM=android-26 APP_OPTIM=release
    APP_SUPPORT_FLEXIBLE_PAGE_SIZES=true ${parts}
    WORKING_DIRECTORY "${work}" COMMAND_ERROR_IS_FATAL ANY)

# Keep the NDK's archive order. Windows make's echo may leave literal
# quotes around every MRI directive, which llvm-ar rejects.
set(script "create libshaderc_combined.a\n")
foreach(part IN LISTS parts)
    string(APPEND script "addlib lib${part}.a\n")
endforeach()
file(WRITE "${work}/combine.ar" "${script}save\nend\n")
set(obj "${work}/obj/local/${ABI}")
execute_process(COMMAND "${ar}" -M WORKING_DIRECTORY "${obj}"
    INPUT_FILE "${work}/combine.ar" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${strip}" --strip-debug "${obj}/libshaderc_combined.a" COMMAND_ERROR_IS_FATAL ANY)
file(COPY "${src}/libshaderc/include/shaderc" DESTINATION "${out}/include")
file(COPY_FILE "${obj}/libshaderc_combined.a" "${out}/libshaderc_combined.a" ONLY_IF_DIFFERENT)
message(STATUS "Built ${ABI} shaderc. Configure with -DMAHO_ANDROID_SHADERC_ROOT=${OUTPUT}")
