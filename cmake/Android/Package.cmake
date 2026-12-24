cmake_minimum_required(VERSION 3.25)
# Build the NativeActivity adapter directly with the existing JDK and SDK.
file(TO_CMAKE_PATH "$ENV{ANDROID_HOME}" sdk)
file(TO_CMAKE_PATH "$ENV{JAVA_HOME}" jdk)
set(tools "${sdk}/build-tools/${TOOLS_VERSION}")
set(android_jar "${sdk}/platforms/android-${PLATFORM_API}/android.jar")
set(d8 "${tools}/lib/d8.jar")
set(signer "${tools}/lib/apksigner.jar")
find_program(aapt2 aapt2 PATHS "${tools}" NO_DEFAULT_PATH REQUIRED)
find_program(zipalign zipalign PATHS "${tools}" NO_DEFAULT_PATH REQUIRED)
find_program(jar jar HINTS "${jdk}/bin" REQUIRED)
find_program(java java HINTS "${jdk}/bin" REQUIRED)
find_program(javac javac HINTS "${jdk}/bin" REQUIRED)
if(NOT EXISTS "${android_jar}" OR NOT EXISTS "${signer}" OR NOT EXISTS "${d8}")
    message(FATAL_ERROR "Check ANDROID_HOME, SDK platform ${PLATFORM_API}, and Build Tools ${TOOLS_VERSION}")
endif()

set(apk "${OUTPUT}/${APP}.apk")
set(unsigned "${OUTPUT}/${APP}-unsigned.apk")
set(unaligned "${STAGE}/unaligned.apk")
set(aligned "${STAGE}/aligned.apk")
set(native "lib/${ABI}/lib${APP}.so")
file(MAKE_DIRECTORY "${OUTPUT}" "${STAGE}/lib/${ABI}" "${STAGE}/classes" "${STAGE}/dex")
# Invalidate the managed outputs first to avoid mistaking a stale APK for this build.
file(REMOVE "${apk}" "${unsigned}")

set(activity "${CMAKE_CURRENT_LIST_DIR}/../../Engine/Runtime/Private/Android/MahoActivity.java")
set(input "${CMAKE_CURRENT_LIST_DIR}/../../Engine/Core/Private/HAL/Android/MahoInput.java")
# Collect only classes emitted for this build, including HAL view adapters.
set(java_classes "${STAGE}/input-classes")
file(MAKE_DIRECTORY "${java_classes}")
file(GLOB_RECURSE old_classes "${java_classes}/*.class")
if(old_classes)
    file(REMOVE ${old_classes})
endif()
execute_process(COMMAND "${javac}" --release 8 -encoding UTF-8 -classpath "${android_jar}"
    -d "${java_classes}" "${activity}" "${input}" COMMAND_ERROR_IS_FATAL ANY)
file(GLOB_RECURSE compiled_classes "${java_classes}/*.class")
execute_process(COMMAND "${java}" -cp "${d8}" com.android.tools.r8.D8
    --lib "${android_jar}" --min-api "${MIN_API}" --output "${STAGE}/dex"
    ${compiled_classes}
    COMMAND_ERROR_IS_FATAL ANY)

set(asset_args)
if(ASSETS)
    if(NOT IS_DIRECTORY "${ASSETS}")
        message(FATAL_ERROR "Missing Android assets directory: ${ASSETS}")
    endif()
    set(asset_args -A "${ASSETS}")
endif()
execute_process(COMMAND "${aapt2}" link -I "${android_jar}"
    --manifest "${STAGE}/AndroidManifest.xml" ${asset_args} -o "${unaligned}"
    COMMAND_ERROR_IS_FATAL ANY)
if(CONFIG STREQUAL "Shipping")
    execute_process(COMMAND "${STRIP}" --strip-unneeded -o "${STAGE}/${native}" "${LIB}"
        COMMAND_ERROR_IS_FATAL ANY)
else()
    file(COPY_FILE "${LIB}" "${STAGE}/${native}")
endif()
execute_process(COMMAND "${jar}" --update --file "${unaligned}" --no-compress
    -C "${STAGE}/dex" classes.dex
    -C "${STAGE}" "${native}"
    -C "${CMAKE_CURRENT_LIST_DIR}/../.." LICENSE.Maho2.txt COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${zipalign}" -P 16 -f 4 "${unaligned}" "${aligned}"
    COMMAND_ERROR_IS_FATAL ANY)

if(CONFIG STREQUAL "Development")
    # Disposable development identity, local to this ignored Android build tree.
    set(keystore "${STAGE}/development.p12")
    if(NOT EXISTS "${keystore}")
        find_program(keytool keytool HINTS "${jdk}/bin" REQUIRED)
        execute_process(COMMAND "${keytool}" -genkeypair -noprompt
            -keystore "${keystore}" -storetype PKCS12 -storepass android -keypass android
            -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 3650
            -dname "CN=Maho Development,O=Android,C=US" COMMAND_ERROR_IS_FATAL ANY)
    endif()
    set(sign_options --ks "${keystore}" --ks-key-alias androiddebugkey
        --ks-pass pass:android --key-pass pass:android)
elseif(CONFIG STREQUAL "Shipping")
    if("$ENV{MAHO_ANDROID_KEYSTORE}" STREQUAL "")
        if(REQUIRE_SIGNING)
            message(FATAL_ERROR "Shipping signing required. Set MAHO_ANDROID_KEYSTORE and credentials (Docs/Android.md).")
        endif()
        file(COPY_FILE "${aligned}" "${unsigned}")
        message(WARNING "Unsigned Android build for inspection only: ${unsigned}")
        return()
    endif()
    if("$ENV{MAHO_ANDROID_KEY_ALIAS}" STREQUAL "" OR "$ENV{MAHO_ANDROID_STORE_PASS}" STREQUAL "")
        message(FATAL_ERROR "Shipping requires MAHO_ANDROID_KEY_ALIAS and MAHO_ANDROID_STORE_PASS")
    endif()
    set(sign_options --ks "$ENV{MAHO_ANDROID_KEYSTORE}" --ks-key-alias "$ENV{MAHO_ANDROID_KEY_ALIAS}"
        --ks-pass env:MAHO_ANDROID_STORE_PASS)
    if("$ENV{MAHO_ANDROID_KEY_PASS}" STREQUAL "")
        list(APPEND sign_options --key-pass env:MAHO_ANDROID_STORE_PASS)
    else()
        list(APPEND sign_options --key-pass env:MAHO_ANDROID_KEY_PASS)
    endif()
else()
    message(FATAL_ERROR "Unknown Android configuration: ${CONFIG}")
endif()

set(signed "${STAGE}/signed.apk")
execute_process(COMMAND "${java}" -jar "${signer}" sign --v4-signing-enabled false
    ${sign_options} --out "${signed}" "${aligned}" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${zipalign}" -c -P 16 4 "${signed}" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${java}" -jar "${signer}" verify --verbose "${signed}"
    COMMAND_ERROR_IS_FATAL ANY)
file(COPY_FILE "${signed}" "${apk}")
message(STATUS "Signed Android package: ${apk}")
