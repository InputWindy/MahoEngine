include("${MAHO_ROOT}/cmake/Apple/Bundle.cmake")

function(maho_platform_application target assets identifier)
    if(MAHO_MODULAR)
        message(FATAL_ERROR "iOS requires -DMAHO_MODULAR=OFF")
    endif()
    if(NOT MAHO_IOS_SIMULATOR AND NOT "$ENV{MAHO_IOS_BUNDLE_ID}" STREQUAL "")
        set(identifier "$ENV{MAHO_IOS_BUNDLE_ID}")
    endif()
    maho_apple_bundle(${target} "${assets}" "${identifier}")
    target_sources(${target} PRIVATE
        "${MAHO_ROOT}/Engine/Runtime/Private/IOS/IOSEntryPoint.mm")
    target_link_libraries(${target} PRIVATE "-framework UIKit" "-framework Foundation")
    set_target_properties(${target} PROPERTIES
        XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES
        XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2")
    if(MAHO_IOS_SIMULATOR)
        # Sign locally for Simulator. Never use a device profile or export an IPA.
        set_target_properties(${target} PROPERTIES
            XCODE_ATTRIBUTE_CODE_SIGN_STYLE Manual
            XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "-"
            XCODE_ATTRIBUTE_DEVELOPMENT_TEAM ""
            XCODE_ATTRIBUTE_PROVISIONING_PROFILE_SPECIFIER "")
        return()
    endif()

    set(team "$ENV{MAHO_APPLE_TEAM_ID}")
    set(profile "$ENV{MAHO_IOS_PROFILE}")
    set(identity "$ENV{MAHO_IOS_SIGN_IDENTITY}")
    if(team AND profile)
        if(NOT identity)
            set(identity "$<IF:$<CONFIG:Shipping>,Apple Distribution,Apple Development>")
        endif()
        set_target_properties(${target} PROPERTIES
            XCODE_ATTRIBUTE_CODE_SIGN_STYLE Manual
            XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "${identity}"
            XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${team}"
            XCODE_ATTRIBUTE_PROVISIONING_PROFILE_SPECIFIER "${profile}")
    elseif(team AND MAHO_CONFIGURATION STREQUAL "Development")
        set_target_properties(${target} PROPERTIES
            XCODE_ATTRIBUTE_CODE_SIGN_STYLE Automatic
            XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${team}")
    else()
        if(MAHO_REQUIRE_SIGNING)
            message(FATAL_ERROR "Set MAHO_APPLE_TEAM_ID and MAHO_IOS_PROFILE before configuring an iOS release")
        endif()
        message(STATUS "Building an unsigned iOS app for compile checks only. The IPA target needs a provisioned device build.")
        set_target_properties(${target} PROPERTIES XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED NO)
    endif()
    add_custom_target(maho_package
        COMMAND "${CMAKE_COMMAND}"
            "-DAPP=$<TARGET_BUNDLE_DIR:${target}>"
            "-DDEST=${MAHO_PACKAGE_DIR}"
            "-DNAME=${target}"
            -P "${MAHO_ROOT}/cmake/Apple/PackageIOS.cmake"
        DEPENDS ${target} VERBATIM)
endfunction()
