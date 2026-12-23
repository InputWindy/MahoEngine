include_guard(GLOBAL)

# Phase 1 subset of Maho2's plugin target. Module source is identical in both modes.
function(maho_add_plugin)
    cmake_parse_arguments(PARSE_ARGV 0 P "" "NAME" "SOURCES;PRIVATE_DEPS")
    if(NOT P_NAME MATCHES "^[A-Za-z_][A-Za-z0-9_]*$" OR NOT P_SOURCES OR P_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "maho_add_plugin(NAME identifier SOURCES ... [PRIVATE_DEPS ...])")
    endif()
    if(MAHO_MODULAR)
        add_library(${P_NAME} SHARED ${P_SOURCES})
    else()
        add_library(${P_NAME} STATIC ${P_SOURCES})
        target_compile_definitions(${P_NAME} PRIVATE MAHO_STATIC_MODULE_ENTRY=MahoGetModuleDescriptor_${P_NAME})
    endif()
    maho_configure_target(${P_NAME})
    maho_generate_export_header(${P_NAME} ${P_NAME})
    string(TOUPPER "${P_NAME}" upper)
    target_compile_definitions(${P_NAME} PRIVATE
        MAHO_PLUGIN_HEADER="${P_NAME}Export.h"
        MAHO_PLUGIN_API=${upper}_API)
    target_link_libraries(${P_NAME} PRIVATE Maho::Core ${P_PRIVATE_DEPS})
    if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/Public")
        target_include_directories(${P_NAME} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
    endif()
endfunction()

# One explicit reference per linked factory prevents dead stripping. Shared
# plugins are only build dependencies and never enter the host's import table.
function(maho_link_plugins host)
    set(decls "")
    set(sources "")
    list(LENGTH ARGN count)
    foreach(plugin IN LISTS ARGN)
        if(NOT TARGET "${plugin}")
            message(FATAL_ERROR "Unknown Maho plugin ${plugin}")
        endif()
        if(MAHO_MODULAR)
            add_dependencies(${host} ${plugin})
            get_target_property(dest ${host} MAHO_INSTALL_DIR)
            get_target_property(bundle ${host} MACOSX_BUNDLE)
            if(dest)
                install(TARGETS ${plugin} RUNTIME DESTINATION "${dest}" LIBRARY DESTINATION "${dest}")
            elseif(APPLE AND bundle)
                set_property(TARGET ${host} APPEND PROPERTY XCODE_EMBED_FRAMEWORKS ${plugin})
            endif()
            string(APPEND sources "    {nullptr, \"$<TARGET_FILE_NAME:${plugin}>\"},\n")
        else()
            set(entry "MahoGetModuleDescriptor_${plugin}")
            string(APPEND decls "extern \"C\" const ::Maho::FModuleDescriptor* ${entry}();\n")
            string(APPEND sources "    {&::${entry}, nullptr},\n")
            target_link_libraries(${host} PRIVATE ${plugin})
        endif()
    endforeach()
    set(dir "${CMAKE_CURRENT_BINARY_DIR}/MahoPlugins/${host}/$<CONFIG>")
    file(GENERATE OUTPUT "${dir}/MahoPlugins.h" CONTENT
"#pragma once
#include <Core/Module/Module.h>
#include <array>
${decls}namespace Maho {
inline constexpr std::array<FModuleSource, ${count}> Plugins{{
${sources}}};
}
")
    target_include_directories(${host} PRIVATE "${dir}")
    target_link_libraries(${host} PRIVATE Maho::Core)
endfunction()
