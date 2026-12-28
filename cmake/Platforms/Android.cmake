# The app is a single shared object. Core and the C++ runtime are linked into it.
set(MAHO_ANDROID_COMPILE_SDK 36 CACHE STRING "Installed Android SDK platform for javac, D8 and AAPT2")
set(MAHO_ANDROID_TARGET_SDK 36 CACHE STRING "Android target API declared in the manifest")
set(MAHO_ANDROID_BUILD_TOOLS 36.1.0 CACHE STRING "Installed Android SDK Build Tools version")
set(MAHO_ANDROID_VERSION_CODE 1 CACHE STRING "Android package version code")

function(maho_platform_application target assets identifier)
    if(MAHO_MODULAR OR NOT ANDROID_STL STREQUAL "c++_static")
        message(FATAL_ERROR "Android native APK packaging requires MAHO_MODULAR=OFF and ANDROID_STL=c++_static")
    endif()
    if(NOT identifier MATCHES "^[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)+$")
        message(FATAL_ERROR "Invalid Android application ID: ${identifier}")
    endif()

    set(glue "${CMAKE_ANDROID_NDK}/sources/android/native_app_glue")
    # Build the NDK C source with its own flags. NativeActivity looks up
    # ANativeActivity_onCreate in the app library at runtime.
    add_library(${target}_ndk_glue OBJECT "${glue}/android_native_app_glue.c")
    set_target_properties(${target}_ndk_glue PROPERTIES C_VISIBILITY_PRESET default)
    target_sources(${target} PRIVATE
        "${MAHO_ROOT}/Engine/Runtime/Private/Android/AndroidEntryPoint.cpp"
        $<TARGET_OBJECTS:${target}_ndk_glue>)
    target_include_directories(${target} PRIVATE "${glue}")
    target_compile_definitions(${target} PRIVATE MAHO_ANDROID_APP_ID="${identifier}")
    target_link_libraries(${target} PRIVATE android log)
    target_link_options(${target} PRIVATE "LINKER:-z,max-page-size=16384")

    set(stage "${CMAKE_CURRENT_BINARY_DIR}/apk/${target}")
    set(min_sdk "${MAHO_ANDROID_MIN_SDK}")
    if(NOT MAHO_ANDROID_TARGET_SDK MATCHES "^[0-9]+$" OR MAHO_ANDROID_TARGET_SDK LESS min_sdk)
        message(FATAL_ERROR "MAHO_ANDROID_TARGET_SDK must be at least the configured minimum API ${min_sdk}")
    endif()
    if(NOT MAHO_ANDROID_COMPILE_SDK MATCHES "^[0-9]+$" OR MAHO_ANDROID_COMPILE_SDK LESS 33
       OR MAHO_ANDROID_COMPILE_SDK LESS MAHO_ANDROID_TARGET_SDK)
        message(FATAL_ERROR "MAHO_ANDROID_COMPILE_SDK must be at least 33 and >= MAHO_ANDROID_TARGET_SDK")
    endif()
    set(version "${PROJECT_VERSION}")
    if(NOT version)
        set(version "1.0")
    endif()
    set(debuggable false)
    if(CMAKE_BUILD_TYPE STREQUAL "Development")
        set(debuggable true)
    endif()
    set(network_permission "")
    if(app_NETWORK)
        set(network_permission "    <uses-permission android:name=\"android.permission.INTERNET\" />\n")
    endif()
    configure_file("${MAHO_ROOT}/cmake/Android/AndroidManifest.xml.in"
                   "${stage}/AndroidManifest.xml" @ONLY)
    add_custom_target(${target}_apk
        COMMAND "${CMAKE_COMMAND}"
            "-DAPP=${target}"
            "-DLIB=$<TARGET_FILE:${target}>"
            "-DABI=${ANDROID_ABI}"
            "-DASSETS=${assets}"
            "-DSTAGE=${stage}"
            "-DOUTPUT=${MAHO_PACKAGE_DIR}"
            "-DCONFIG=$<CONFIG>"
            "-DSTRIP=${CMAKE_STRIP}"
            "-DPLATFORM_API=${MAHO_ANDROID_COMPILE_SDK}"
            "-DMIN_API=${min_sdk}"
            "-DTOOLS_VERSION=${MAHO_ANDROID_BUILD_TOOLS}"
            "-DREQUIRE_SIGNING=${MAHO_REQUIRE_SIGNING}"
            -P "${MAHO_ROOT}/cmake/Android/Package.cmake"
        DEPENDS ${target}
        COMMENT "Packaging ${target} for Android"
        VERBATIM)
    if(NOT TARGET maho_package)
        add_custom_target(maho_package)
    endif()
    add_dependencies(maho_package ${target}_apk)
endfunction()
