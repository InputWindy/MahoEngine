# Copyright (c) 2026 Maho Engine contributors.
# Optional native build for the GameNetworkingSockets provider. On Windows
# run from a VS x64 developer prompt. The install is local to this build.
# cmake -DCONFIGURATION=Development -P Plugins/Network/Private/GameNetworkingSockets/BuildProtobuf.cmake
# Repeat with Shipping for the static MSVC runtime. The SDK and host tools
# are isolated from the system. Prepopulate -DROOT with the three release
# archives for offline builds on Windows.
cmake_minimum_required(VERSION 3.25)

if(NOT CMAKE_SCRIPT_MODE_FILE)
    message(FATAL_ERROR "Run BuildProtobuf.cmake separately with cmake -P.")
endif()
if(CONFIGURATION STREQUAL "Development")
    set(runtime md)
    set(static_runtime OFF)
elseif(CONFIGURATION STREQUAL "Shipping")
    set(runtime mt)
    set(static_runtime ON)
else()
    message(FATAL_ERROR "Specify -DCONFIGURATION=Development or -DCONFIGURATION=Shipping.")
endif()
if(CMAKE_HOST_WIN32 AND NOT "$ENV{VSCMD_ARG_TGT_ARCH}" STREQUAL "x64")
    message(FATAL_ERROR "Use the Visual Studio x64 Native Tools Command Prompt.")
endif()
find_program(ninja NAMES ninja REQUIRED HINTS
    "$ENV{VSINSTALLDIR}/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja"
    "$ENV{VSINSTALLDIR}/MSBuild/Google/Android/bin")

if(NOT DEFINED ROOT)
    set(ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../../Build/Network/gns-deps/v37")
endif()
get_filename_component(root "${ROOT}" ABSOLUTE)
file(MAKE_DIRECTORY "${root}")
file(LOCK "${root}/build.lock" GUARD PROCESS TIMEOUT 0)

# Reuse verified release archives if already present. The Abseil release
# matches protobuf's cmake/dependencies.cmake. Disable all implicit fetches.
function(unpack url sha256 destination)
    get_filename_component(name "${url}" NAME)
    set(archive "${root}/${name}")
    file(DOWNLOAD "${url}" "${archive}" TLS_VERIFY ON TIMEOUT 300
        EXPECTED_HASH "SHA256=${sha256}")
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${destination}")
endfunction()
unpack("https://github.com/protocolbuffers/protobuf/releases/download/v37.1/protobuf-37.1.tar.gz"
    "860ce50b453364b758cec7edd13d9adbb999e00eca5a535bc5bbe5c0d2e7cb61" "${root}")
unpack("https://github.com/abseil/abseil-cpp/releases/download/20250814.1/abseil-cpp-20250814.1.tar.gz"
    "1692f77d1739bacf3f94337188b78583cf09bab7e420d2dc6c5605a4f86785a1" "${root}")

set(protobuf "${root}/protobuf-37.1")
set(abseil "${root}/abseil-cpp-20250814.1")
set(build "${root}/build-${runtime}")
set(prefix "${root}/${runtime}")
if(CMAKE_HOST_WIN32)
    # The host-only compiler's upb dependency uses C23 initializers unsupported
    # by MSVC 19.38. Use the same release's official compiler without patching
    # upstream. Build all linked runtime libraries from source for each CRT.
    unpack("https://github.com/protocolbuffers/protobuf/releases/download/v37.1/protoc-37.1-win64.zip"
        "45c8ba4bd45cee831504da9a1bd410e5c50e3a48bf658553de5586071e7640c0" "${root}/host")
    set(compiler_options -Dprotobuf_BUILD_PROTOC_BINARIES=OFF -Dprotobuf_BUILD_LIBUPB=OFF
        -Dprotobuf_BUILD_LIBPROTOC=OFF)
else()
    # Development plugins link these static libraries into a shared object.
    set(compiler_options -DCMAKE_POSITION_INDEPENDENT_CODE=ON)
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -G Ninja -S "${protobuf}" -B "${build}"
    "-DCMAKE_MAKE_PROGRAM=${ninja}" "-DCMAKE_INSTALL_PREFIX=${prefix}"
    "-DFETCHCONTENT_SOURCE_DIR_ABSL=${abseil}" -DFETCHCONTENT_FULLY_DISCONNECTED=ON
    -Dprotobuf_FORCE_FETCH_DEPENDENCIES=ON -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=17
    -Dprotobuf_MSVC_STATIC_RUNTIME=${static_runtime} -DABSL_MSVC_STATIC_RUNTIME=${static_runtime}
    -Dprotobuf_BUILD_SHARED_LIBS=OFF -Dprotobuf_BUILD_TESTS=OFF -Dprotobuf_WITH_ZLIB=OFF
    -Dprotobuf_BUILD_EXAMPLES=OFF -Dprotobuf_DISABLE_RTTI=ON ${compiler_options}
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${build}" --parallel 4 --target install
    COMMAND_ERROR_IS_FATAL ANY)
file(INSTALL "${protobuf}/LICENSE" DESTINATION "${prefix}/licenses" RENAME LICENSE.Protobuf.txt)
file(INSTALL "${protobuf}/third_party/utf8_range/LICENSE" DESTINATION "${prefix}/licenses"
    RENAME LICENSE.utf8_range.txt)
file(INSTALL "${abseil}/LICENSE" DESTINATION "${prefix}/licenses" RENAME LICENSE.Abseil.txt)
if(CMAKE_HOST_WIN32)
    file(INSTALL "${root}/host/bin/protoc.exe" DESTINATION "${prefix}/bin")
    set(protoc "${prefix}/bin/protoc.exe")
else()
    set(protoc "${prefix}/bin/protoc")
endif()
execute_process(COMMAND "${protoc}" --version OUTPUT_VARIABLE compiler_version
    OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
if(NOT compiler_version STREQUAL "libprotoc 37.1")
    message(FATAL_ERROR "Unexpected compiler version ${compiler_version}")
endif()
message(STATUS "Configure Maho using -DCMAKE_PREFIX_PATH=${prefix} -DProtobuf_PROTOC_EXECUTABLE=${protoc}")
