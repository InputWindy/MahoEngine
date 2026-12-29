# Copyright (c) 2026 Maho Engine contributors.
# Desktop AssetCompiler only.  The official sdist includes the C++ sources
# and library definitions without the large example assets.  No Python build.
include_guard(GLOBAL)
include(MahoThirdParty)

function(maho_materialx_dependencies)
    if(TARGET Maho::OfflineMaterialX)
        return()
    endif()
    if(MAHO_MOBILE)
        message(FATAL_ERROR "MaterialX is only available to the desktop asset compiler")
    endif()

    set(MATERIALX_MAJOR_VERSION 1)
    set(MATERIALX_MINOR_VERSION 39)
    set(MATERIALX_BUILD_VERSION 4)
    set(version "${MATERIALX_MAJOR_VERSION}.${MATERIALX_MINOR_VERSION}.${MATERIALX_BUILD_VERSION}")
    set(release "materialx-${version}")
    set(sha256 "652126537195beac2c63beff7891cb2a0f6b6340ff297831e851154961ec1943")
    set(url "https://files.pythonhosted.org/packages/7a/f5/0d20693da8866c95eac48567df8f6da9bb89eefcfaf164b16ebd00b73430/${release}.tar.gz")
    set(MAHO_MATERIALX_ARCHIVE "" CACHE FILEPATH "Local copy of the official ${release}.tar.gz source archive")
    set(archive "${MAHO_MATERIALX_ARCHIVE}")
    if(NOT archive)
        foreach(cache IN ITEMS "${MAHO_DEPS_CACHE_DIR}" "${MAHO_ROOT}/Build/MaterialXSDK" "${CMAKE_CURRENT_BINARY_DIR}")
            if(EXISTS "${cache}/${release}.tar.gz")
                set(archive "${cache}/${release}.tar.gz")
                break()
            endif()
        endforeach()
    endif()
    if(archive)
        file(SHA256 "${archive}" actual)
        if(NOT actual STREQUAL sha256)
            message(FATAL_ERROR "Expected ${release}.tar.gz with SHA256 ${sha256}, got ${actual} in ${archive}")
        endif()
    elseif(FETCHCONTENT_FULLY_DISCONNECTED)
        message(FATAL_ERROR "Offline build requires -DMAHO_MATERIALX_ARCHIVE=/path/to/${release}.tar.gz")
    else()
        set(archive "${CMAKE_CURRENT_BINARY_DIR}/${release}.tar.gz")
        file(DOWNLOAD "${url}" "${archive}.part" TLS_VERIFY ON EXPECTED_HASH "SHA256=${sha256}"
             TIMEOUT 120 INACTIVITY_TIMEOUT 30)
        file(RENAME "${archive}.part" "${archive}")
    endif()

    # Keep extraction and generated headers private to each build tree.  The
    # upstream top-level project also adds shader generators and install rules.
    set(definitions stdlib/stdlib_defs.mtlx pbrlib/pbrlib_defs.mtlx nprlib/nprlib_defs.mtlx
                    bxdf/standard_surface.mtlx bxdf/open_pbr_surface.mtlx)
    list(TRANSFORM definitions PREPEND "${release}/libraries/" OUTPUT_VARIABLE entries)
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}"
         PATTERNS "${release}/LICENSE" "${release}/source/MaterialXCore"
                  "${release}/source/MaterialXFormat" ${entries})
    set(root "${CMAKE_CURRENT_BINARY_DIR}/${release}")
    set(MATERIALX_BUILD_SHARED_LIBS OFF)
    string(REPLACE "." "_" suffix "${version}")
    set(MATERIALX_NAMESPACE "MaterialX_v${suffix}")
    configure_file("${root}/source/MaterialXCore/Generated.h.in" "${root}/generated/MaterialXCore/Generated.h")

    foreach(component IN ITEMS Core Format)
        set(target "MahoMaterialX${component}")
        file(GLOB sources "${root}/source/MaterialX${component}/*.cpp")
        add_library(${target} STATIC EXCLUDE_FROM_ALL ${sources})
        _maho_configure_third_party_target(${target})
        set_target_properties(${target} PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
        target_include_directories(${target} SYSTEM PUBLIC "${root}/generated" "${root}/source")
        if(MSVC)
            target_compile_options(${target} PRIVATE /utf-8)
            if(CMAKE_GENERATOR MATCHES "Visual Studio")
                target_compile_options(${target} PRIVATE /MP)
            endif()
        endif()
    endforeach()
    # Format embeds its patched pugixml 1.9.  Assimp has a different header-only
    # version in the same executable, so the two must not share C++ symbols.
    target_sources(MahoMaterialXFormat PRIVATE "${root}/source/MaterialXFormat/External/PugiXML/pugixml.cpp")
    target_link_libraries(MahoMaterialXFormat PUBLIC MahoMaterialXCore)
    # Embed only the declarations used by the offline translator.  Building
    # the generated translation unit separately keeps it out of import edits.
    set(embedded "${root}/generated/Libraries.cpp")
    set(generator "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/EmbedLibraries.cmake")
    list(TRANSFORM entries PREPEND "${CMAKE_CURRENT_BINARY_DIR}/")
    add_custom_command(OUTPUT "${embedded}"
        COMMAND "${CMAKE_COMMAND}" "-DROOT=${root}/libraries" "-DNAMES=${definitions}"
            "-DOUTPUT=${embedded}" -P "${generator}"
        DEPENDS "${generator}" ${entries} VERBATIM)
    add_library(MahoMaterialXXml STATIC EXCLUDE_FROM_ALL "${embedded}"
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Libraries.h"
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/XmlPreflight.cpp"
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/XmlPreflight.h")
    maho_configure_target(MahoMaterialXXml)
    target_include_directories(MahoMaterialXXml PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
    target_link_libraries(MahoMaterialXXml PRIVATE MahoMaterialXFormat)
    foreach(target IN ITEMS MahoMaterialXFormat MahoMaterialXXml)
        target_compile_definitions(${target} PRIVATE pugi=maho_materialx_pugi)
    endforeach()

    add_library(MahoOfflineMaterialX INTERFACE)
    add_library(Maho::OfflineMaterialX ALIAS MahoOfflineMaterialX)
    target_link_libraries(MahoOfflineMaterialX INTERFACE MahoMaterialXXml MahoMaterialXFormat)
    target_include_directories(MahoOfflineMaterialX INTERFACE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
endfunction()

function(maho_materialx_notices target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/LICENSE.MaterialX.txt"
            "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/LICENSE.pugixml.txt"
            "$<TARGET_FILE_DIR:${target}>" VERBATIM)
endfunction()
