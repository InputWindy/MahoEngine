cmake_minimum_required(VERSION 3.25)
if(NOT CMAKE_HOST_APPLE OR NOT EXISTS "${APP}/embedded.mobileprovision")
    message(FATAL_ERROR
        "IPA requires an iOS device build with a provisioning profile. Set MAHO_APPLE_TEAM_ID, MAHO_IOS_PROFILE and MAHO_IOS_BUNDLE_ID before configuring.")
endif()
execute_process(COMMAND /usr/bin/codesign --verify --strict --deep "${APP}"
    COMMAND_ERROR_IS_FATAL ANY)

# This target is for development or ad hoc deployment to registered devices.
# Do not publish an App Store-only profile as a directly installable IPA.
execute_process(
    COMMAND /usr/bin/security cms -D -i "${APP}/embedded.mobileprovision"
    COMMAND /usr/bin/plutil -extract ProvisionedDevices xml1 -o - -
    OUTPUT_QUIET RESULT_VARIABLE devices)
if(NOT devices EQUAL 0)
    message(FATAL_ERROR "Expected a development or ad hoc provisioning profile with registered devices")
endif()

file(MAKE_DIRECTORY "${DEST}")
string(RANDOM LENGTH 12 nonce)
set(stage "${CMAKE_CURRENT_BINARY_DIR}/ipa-${nonce}")
file(MAKE_DIRECTORY "${stage}/Payload")
execute_process(COMMAND /usr/bin/ditto "${APP}" "${stage}/Payload/${NAME}.app"
    COMMAND_ERROR_IS_FATAL ANY)
set(ipa "${DEST}/${NAME}.ipa")
execute_process(COMMAND /usr/bin/ditto -c -k --keepParent --norsrc
    "${stage}/Payload" "${ipa}" COMMAND_ERROR_IS_FATAL ANY)
file(REMOVE_RECURSE "${stage}")
execute_process(COMMAND /usr/bin/unzip -tq "${ipa}" COMMAND_ERROR_IS_FATAL ANY)
message(STATUS "Created ${ipa}")
