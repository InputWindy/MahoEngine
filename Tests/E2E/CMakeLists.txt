add_test(NAME E2E.BundledResource COMMAND MinimalApp
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(E2E.BundledResource PROPERTIES PASS_REGULAR_EXPRESSION "Hello from Maho! 你好")

if(WIN32 OR MAHO_PLATFORM STREQUAL "Linux")
    add_test(NAME E2E.DesktopAssetSwitch COMMAND "${CMAKE_COMMAND}"
        "-DSTAGE_SCRIPT=${MAHO_ROOT}/cmake/StageDesktopAssets.cmake"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/DesktopAssetSwitch.cmake")
endif()

if(TARGET ClassicRTS)
    add_test(NAME E2E.ClassicRTS.Headless COMMAND ClassicRTS --headless-frames 15
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:ClassicRTS>")
    set_tests_properties(E2E.ClassicRTS.Headless PROPERTIES
        PASS_REGULAR_EXPRESSION "ClassicRTS headless run: frames=15.*rhiValErrors=0"
        TIMEOUT 60)
endif()
