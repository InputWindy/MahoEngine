include(GenerateExportHeader)

function(maho_configure_target target)
    target_link_libraries(${target} PRIVATE Maho::BuildConfig)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${MAHO_BIN_DIR}/$<0:>"
        LIBRARY_OUTPUT_DIRECTORY "${MAHO_BIN_DIR}/$<0:>"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<0:>"
        PDB_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/symbols/$<0:>"
        CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
    if(MAHO_PLATFORM STREQUAL "Linux")
        set_target_properties(${target} PROPERTIES BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN")
    elseif(MAHO_PLATFORM STREQUAL "MacOS")
        set_target_properties(${target} PROPERTIES BUILD_RPATH "@loader_path")
    endif()
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4)
        if(NOT MAHO_MODULAR)
            set_target_properties(${target} PROPERTIES MSVC_RUNTIME_LIBRARY MultiThreaded)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

function(maho_generate_export_header target prefix)
    string(TOUPPER "${prefix}" upper)
    set(dir "${CMAKE_CURRENT_BINARY_DIR}/generated/${target}")
    file(MAKE_DIRECTORY "${dir}")
    generate_export_header(${target} BASE_NAME "${prefix}"
        EXPORT_MACRO_NAME "${upper}_API"
        EXPORT_FILE_NAME "${dir}/${prefix}Export.h")
    target_include_directories(${target} PUBLIC "${dir}")
    get_target_property(kind ${target} TYPE)
    if(kind STREQUAL "STATIC_LIBRARY")
        target_compile_definitions(${target} PUBLIC "${upper}_STATIC_DEFINE")
    endif()
endfunction()
