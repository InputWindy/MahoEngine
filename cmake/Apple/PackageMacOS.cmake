cmake_minimum_required(VERSION 3.25)
if(NOT CMAKE_HOST_APPLE OR NOT IS_DIRECTORY "${APP}/Contents")
    message(FATAL_ERROR "Packaging requires a macOS host and an existing .app bundle")
endif()
if(IDENTITY STREQUAL "-" AND REQUIRE_SIGNING)
    message(FATAL_ERROR "Set MAHO_MACOS_SIGN_IDENTITY before reconfiguring to request Developer ID signing")
endif()
file(MAKE_DIRECTORY "${DEST}")
execute_process(COMMAND /usr/bin/codesign --verify --strict --deep "${APP}"
    COMMAND_ERROR_IS_FATAL ANY)

# Make an isolated copy. The original build's application bundle is not modified.
string(RANDOM LENGTH 12 nonce)
set(stage "${CMAKE_CURRENT_BINARY_DIR}/dmg-${nonce}")
file(MAKE_DIRECTORY "${stage}")
execute_process(COMMAND /usr/bin/ditto "${APP}" "${stage}/${NAME}.app"
    COMMAND_ERROR_IS_FATAL ANY)
set(dmg "${DEST}/${NAME}.dmg")
if(IDENTITY STREQUAL "-")
    set(dmg "${DEST}/${NAME}-adhoc.dmg")
    message(STATUS "Using an ad hoc app signature for local testing")
endif()
execute_process(COMMAND /usr/bin/hdiutil create -quiet -ov -format UDZO
    -volname "${NAME}" -srcfolder "${stage}" "${dmg}" COMMAND_ERROR_IS_FATAL ANY)
file(REMOVE_RECURSE "${stage}")
if(NOT IDENTITY STREQUAL "-")
    execute_process(COMMAND /usr/bin/codesign --sign "${IDENTITY}" --timestamp "${dmg}"
        COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND /usr/bin/codesign --verify --strict "${dmg}"
        COMMAND_ERROR_IS_FATAL ANY)
endif()
execute_process(COMMAND /usr/bin/hdiutil verify -quiet "${dmg}" COMMAND_ERROR_IS_FATAL ANY)
message(STATUS "Created ${dmg}")
