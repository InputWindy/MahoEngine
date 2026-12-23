# Install an explicit allowlist. Never glob Binaries/, where unit tests also live.
function(maho_desktop_package target assets identifier)
    set(product "${target}")
    if(MAHO_CONFIGURATION STREQUAL "Development")
        string(APPEND product "-Development")
    endif()
    set(cpack_command "${CMAKE_CPACK_COMMAND}")
    add_custom_target(${target}_assets
        COMMAND "${CMAKE_COMMAND}" "-DSOURCE=${assets}" "-DBIN=${MAHO_BIN_DIR}"
            "-DOUTPUT_ROOT=${CMAKE_SOURCE_DIR}/Binaries"
            -P "${MAHO_ROOT}/cmake/StageDesktopAssets.cmake"
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        VERBATIM)
    add_dependencies(${target} ${target}_assets)
    if(WIN32)
        set(dest ".")
        set(asset_dest "Assets")
        if(CMAKE_VERSION VERSION_LESS 3.30)
            message(FATAL_ERROR "CPack's WiX 4 generator requires CMake 3.30+ for Windows packages")
        endif()
        set(CPACK_GENERATOR "ZIP;WIX")
        set(CPACK_WIX_PROGRAM_MENU_FOLDER "Maho")
        set(CPACK_PACKAGE_EXECUTABLES "${target}" "${product}")
        set(CPACK_RESOURCE_FILE_LICENSE "${MAHO_ROOT}/LICENSE.Maho2.txt")
        set(CPACK_WIX_VERSION 4)
        set(wix_work "${CMAKE_BINARY_DIR}/wix-tmp/${target}")
        file(MAKE_DIRECTORY "${wix_work}")
        set(CPACK_WIX_BUILD_EXTRA_FLAGS -intermediatefolder "${wix_work}")
        string(UUID CPACK_WIX_UPGRADE_GUID NAMESPACE 67a62f08-84ee-4eca-bc8a-5fe4bf03845f
            NAME "${identifier}.${MAHO_ARCH}.${MAHO_CONFIGURATION}" TYPE SHA1 UPPER)
        if(EXISTS "${MAHO_ROOT}/Build/tools/wix4/wix.exe" AND NOT DEFINED ENV{WIX})
            set(CPACK_WIX_ROOT "${MAHO_ROOT}/Build/tools/wix4")
        endif()
        # WiX also uses TMP for its cabinet files. Isolate parallel configurations.
        file(TO_NATIVE_PATH "${wix_work}" tmp)
        set(pack_env "TEMP=${tmp}" "TMP=${tmp}")
        if(IS_DIRECTORY "${MAHO_ROOT}/Build/tools/.wix" AND NOT DEFINED ENV{WIX_EXTENSIONS})
            list(APPEND pack_env "WIX_EXTENSIONS=${MAHO_ROOT}/Build/tools")
        endif()
        set(cpack_command "${CMAKE_COMMAND}" -E env ${pack_env} "${CMAKE_CPACK_COMMAND}")
    else()
        set(dest "opt/${product}")
        set(asset_dest "${dest}/Assets")
        set(CPACK_GENERATOR "TGZ;DEB")
        set(CPACK_PACKAGING_INSTALL_PREFIX "/")
        set(CPACK_DEBIAN_PACKAGE_MAINTAINER "Maho")
        if(MAHO_ARCH STREQUAL "ARM64")
            set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE arm64)
        else()
            set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE amd64)
        endif()
        if(NOT CMAKE_CROSSCOMPILING)
            set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
        endif()
    endif()

    set_property(TARGET ${target} PROPERTY MAHO_INSTALL_DIR "${dest}")
    install(TARGETS ${target} RUNTIME DESTINATION "${dest}")
    if(MAHO_MODULAR)
        install(TARGETS MahoCore MahoRuntime RUNTIME DESTINATION "${dest}" LIBRARY DESTINATION "${dest}")
    endif()
    install(DIRECTORY "${assets}/" DESTINATION "${asset_dest}")
    install(FILES "${MAHO_ROOT}/LICENSE.Maho2.txt" DESTINATION "${dest}")

    set(CPACK_PACKAGE_NAME "${product}")
    set(CPACK_PACKAGE_VENDOR "Maho")
    set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
    set(CPACK_PACKAGE_INSTALL_DIRECTORY "${product}")
    set(CPACK_PACKAGE_FILE_NAME "${target}-${PROJECT_VERSION}-${MAHO_ARCH}-${MAHO_CONFIGURATION}")
    set(CPACK_PACKAGE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/pack")
    set(package_path "${CPACK_PACKAGE_DIRECTORY}/${CPACK_PACKAGE_FILE_NAME}")
    set(CPACK_OUTPUT_CONFIG_FILE "${CMAKE_CURRENT_BINARY_DIR}/CPackConfig.cmake")
    set(CPACK_SOURCE_OUTPUT_CONFIG_FILE "${CMAKE_CURRENT_BINARY_DIR}/CPackSourceConfig.cmake")
    set(CPACK_VERBATIM_VARIABLES YES)
    include(CPack)

    add_custom_target(maho_package
        COMMAND ${cpack_command} --config "${CPACK_OUTPUT_CONFIG_FILE}" -C "$<CONFIG>"
        COMMAND "${CMAKE_COMMAND}" "-DPLATFORM=${MAHO_PLATFORM}"
            "-DSOURCE=${package_path}"
            "-DOUTPUT=${MAHO_PACKAGE_DIR}" "-DREQUIRE_SIGNING=${MAHO_REQUIRE_SIGNING}"
            -P "${MAHO_ROOT}/cmake/SignDesktop.cmake"
        DEPENDS ${target} VERBATIM)
endfunction()
