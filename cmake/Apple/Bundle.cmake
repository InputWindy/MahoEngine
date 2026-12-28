# Apple bundles use the same Assets/ namespace on both platforms. CMake drops
# the Resources/ component on iOS, where the executable and assets are peers.
function(maho_apple_bundle target assets identifier)
    if(NOT CMAKE_GENERATOR STREQUAL "Xcode")
        message(FATAL_ERROR "Select the Xcode generator for the Maho Apple bundle targets")
    endif()
    if(NOT PROJECT_VERSION)
        set(PROJECT_VERSION "1.0.0")
    endif()
    set(local_network_usage "")
    if(app_LOCAL_NETWORK_REASON)
        string(REPLACE "&" "&amp;" reason "${app_LOCAL_NETWORK_REASON}")
        string(REPLACE "<" "&lt;" reason "${reason}")
        string(REPLACE ">" "&gt;" reason "${reason}")
        set(local_network_usage "    <key>NSLocalNetworkUsageDescription</key><string>${reason}</string>\n")
    endif()
    # Preserve CMake's bundle placeholders for its per-target generation step.
    set(plist "${CMAKE_CURRENT_BINARY_DIR}/${target}.plist.in")
    configure_file("${MAHO_ROOT}/cmake/Apple/${CMAKE_SYSTEM_NAME}.plist.in" "${plist}" @ONLY)
    set_target_properties(${target} PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST "${plist}"
        MACOSX_BUNDLE_GUI_IDENTIFIER "${identifier}"
        MACOSX_BUNDLE_BUNDLE_NAME "${target}"
        MACOSX_BUNDLE_BUNDLE_VERSION 1
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${identifier}"
        XCODE_ATTRIBUTE_GENERATE_INFOPLIST_FILE NO)
    target_link_libraries(${target} PRIVATE "-framework CoreFoundation")
    set_source_files_properties("${MAHO_ROOT}/LICENSE.Maho2.txt" PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources" HEADER_FILE_ONLY TRUE)
    target_sources(${target} PRIVATE "${MAHO_ROOT}/LICENSE.Maho2.txt")

    if(assets)
        file(GLOB_RECURSE files CONFIGURE_DEPENDS LIST_DIRECTORIES false
            RELATIVE "${assets}" "${assets}/*")
        foreach(file IN LISTS files)
            get_filename_component(folder "${file}" DIRECTORY)
            set_source_files_properties("${assets}/${file}" PROPERTIES
                MACOSX_PACKAGE_LOCATION "Resources/Assets/${folder}"
                HEADER_FILE_ONLY TRUE)
            target_sources(${target} PRIVATE "${assets}/${file}")
        endforeach()
    endif()
endfunction()
