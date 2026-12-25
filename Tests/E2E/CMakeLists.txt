add_test(NAME E2E.BundledResource COMMAND MinimalApp
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(E2E.BundledResource PROPERTIES PASS_REGULAR_EXPRESSION "Hello from Maho! 你好")

if(WIN32 OR MAHO_PLATFORM STREQUAL "Linux")
    add_test(NAME E2E.DesktopAssetSwitch COMMAND "${CMAKE_COMMAND}"
        "-DSTAGE_SCRIPT=${MAHO_ROOT}/cmake/StageDesktopAssets.cmake"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/DesktopAssetSwitch.cmake")
endif()

if(TARGET ClassicRTS)
    add_test(NAME E2E.ClassicRTS.Baseline COMMAND "${CMAKE_COMMAND}"
        "-DAPP=$<TARGET_FILE:ClassicRTS>" -P "${CMAKE_CURRENT_SOURCE_DIR}/ClassicRTSBaseline.cmake")
    set_tests_properties(E2E.ClassicRTS.Baseline PROPERTIES TIMEOUT 30)
endif()
