# Adapted from Maho2 Render/ShaderCompiler (73e19235e358), copyright (c) 2026 InputWindy.
# MIT license, see LICENSE.Maho2.txt.
#
# Standalone ShaderCompiler plugin: isolates `shaderc` privately inside `MahoShaderCompiler`
# so neither `RHI`, `RDG`, nor any feature plugin sees third-party compiler headers or binaries.
#
# Note on CRT matching: in Maho, both `Development` (RelWithDebInfo) and `Shipping` (Release)
# use the release CRT (`/MD` on MSVC), matching `shaderc_combined.lib`.

find_package(Vulkan REQUIRED)
get_filename_component(_maho_vk_root "${Vulkan_INCLUDE_DIRS}" DIRECTORY)

set(_maho_shaderc_dll "")
if(ANDROID AND MAHO_ANDROID_SHADERC_ROOT)
    # A host SDK is not a substitute for an archive built for this ABI.
    set(_maho_shaderc_lib "${MAHO_ANDROID_SHADERC_ROOT}/${ANDROID_ABI}/libshaderc_combined.a")
    set(_maho_shaderc_include "${MAHO_ANDROID_SHADERC_ROOT}/${ANDROID_ABI}/include")
elseif(WIN32)
    set(_maho_shaderc_lib "")
    # Prefer shaderc_shared.lib (C ABI import library -> shaderc_shared.dll):
    # shaderc_combined.lib is built with a specific MSVC STL minor version (e.g. 14.44+)
    # whose internal vectorized helpers (__std_search_1, __std_remove_8, ...) fail to link
    # when a host uses an older VS 2022 toolset such as 14.38. Linking shaderc_shared avoids
    # STL-ABI coupling completely while keeping shaderc isolated inside MahoShaderCompiler.
    if(EXISTS "${_maho_vk_root}/Lib/shaderc_shared.lib" AND EXISTS "${_maho_vk_root}/Bin/shaderc_shared.dll")
        set(_maho_shaderc_lib "${_maho_vk_root}/Lib/shaderc_shared.lib")
        set(_maho_shaderc_dll "${_maho_vk_root}/Bin/shaderc_shared.dll")
    elseif(EXISTS "${_maho_vk_root}/Lib/shaderc_combined.lib")
        set(_maho_shaderc_lib "${_maho_vk_root}/Lib/shaderc_combined.lib")
    elseif(DEFINED ENV{VULKAN_SDK} AND EXISTS "$ENV{VULKAN_SDK}/Lib/shaderc_shared.lib"
           AND EXISTS "$ENV{VULKAN_SDK}/Bin/shaderc_shared.dll")
        set(_maho_shaderc_lib "$ENV{VULKAN_SDK}/Lib/shaderc_shared.lib")
        set(_maho_shaderc_dll "$ENV{VULKAN_SDK}/Bin/shaderc_shared.dll")
    elseif(DEFINED ENV{VULKAN_SDK} AND EXISTS "$ENV{VULKAN_SDK}/Lib/shaderc_combined.lib")
        set(_maho_shaderc_lib "$ENV{VULKAN_SDK}/Lib/shaderc_combined.lib")
    endif()
else()
    find_library(_maho_shaderc_lib NAMES shaderc_shared shaderc_combined shaderc
        HINTS "${_maho_vk_root}/lib" "${_maho_vk_root}/Lib" "$ENV{VULKAN_SDK}/lib")
endif()

if(NOT (ANDROID AND MAHO_ANDROID_SHADERC_ROOT))
    find_path(_maho_shaderc_include shaderc/shaderc.hpp HINTS ${Vulkan_INCLUDE_DIRS} "$ENV{VULKAN_SDK}/Include" NO_CACHE)
endif()
if(NOT EXISTS "${_maho_shaderc_include}/shaderc/shaderc.hpp" OR NOT EXISTS "${_maho_shaderc_lib}")
    message(FATAL_ERROR
        "Selected ShaderCompiler provider requires shaderc headers and a target shaderc library. "
        "Checked '${_maho_vk_root}/Lib' and VULKAN_SDK. On Android see cmake/Android/Shaderc.cmake "
        "and set MAHO_ANDROID_SHADERC_ROOT for ${ANDROID_ABI}.")
endif()

maho_add_plugin(
    NAME MahoShaderCompiler
    MODULE ShaderCompiler
    DEFAULT
    SOURCES
        Private/ShaderCompilerModule.cpp
        Private/ShaderProgram.cpp
    PRIVATE_DEPS
        Maho::ShaderCompiler
        Maho::Log
        Maho::VFS
)

target_include_directories(MahoShaderCompiler PRIVATE "${_maho_shaderc_include}")
target_link_libraries(MahoShaderCompiler PRIVATE "${_maho_shaderc_lib}")

set(_maho_toolchain "${_maho_shaderc_lib}")
if(_maho_shaderc_dll)
    set(_maho_toolchain "${_maho_shaderc_dll}")
    set_property(TARGET MahoShaderCompiler PROPERTY MAHO_RUNTIME_FILES "${_maho_shaderc_dll}")
    add_custom_command(TARGET MahoShaderCompiler POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${MAHO_BIN_DIR}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_maho_shaderc_dll}" "${MAHO_BIN_DIR}/shaderc_shared.dll"
        COMMENT "Staging shaderc_shared.dll alongside Maho binaries"
    )
endif()

if(MSVC)
    # Prebuilt LunarG shaderc libraries may reference vc140.pdb not shipped in the SDK.
    target_link_options(MahoShaderCompiler PRIVATE /IGNORE:4099)
endif()

# Distinguish SDK builds that share a version string.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_maho_toolchain}")
file(SHA256 "${_maho_toolchain}" _maho_shaderc_id)
target_compile_definitions(MahoShaderCompiler PRIVATE MAHO_SHADERC_BUILD_ID="${_maho_shaderc_id}")
