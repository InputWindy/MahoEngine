include("${MAHO_ROOT}/cmake/Apple/Bundle.cmake")

function(maho_platform_application target assets identifier)
    maho_apple_bundle(${target} "${assets}" "${identifier}")
    target_sources(${target} PRIVATE
        "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    set(identity "$ENV{MAHO_MACOS_SIGN_IDENTITY}")
    if(NOT identity)
        set(identity "-") # ad hoc, local use only
    endif()
    if(NOT identity STREQUAL "-")
        set_target_properties(${target} PROPERTIES XCODE_ATTRIBUTE_ENABLE_HARDENED_RUNTIME YES)
    endif()
    set_target_properties(${target} PROPERTIES
        XCODE_ATTRIBUTE_CODE_SIGN_STYLE Manual
        XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "${identity}"
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "@executable_path/../Frameworks")
    if(MAHO_MODULAR)
        set_target_properties(MahoCore MahoRuntime PROPERTIES
            BUILD_WITH_INSTALL_NAME_DIR TRUE
            INSTALL_NAME_DIR "@rpath")
        set_target_properties(${target} PROPERTIES
            XCODE_EMBED_FRAMEWORKS "MahoCore;MahoRuntime"
            XCODE_EMBED_FRAMEWORKS_CODE_SIGN_ON_COPY YES)
    endif()
    add_custom_target(maho_package
        COMMAND "${CMAKE_COMMAND}"
            "-DAPP=$<TARGET_BUNDLE_DIR:${target}>"
            "-DDEST=${MAHO_PACKAGE_DIR}"
            "-DNAME=${target}"
            "-DIDENTITY=${identity}"
            "-DREQUIRE_SIGNING=${MAHO_REQUIRE_SIGNING}"
            -P "${MAHO_ROOT}/cmake/Apple/PackageMacOS.cmake"
        DEPENDS ${target} VERBATIM)
endfunction()
