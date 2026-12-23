add_executable(MahoEntryTests EntryTests.cpp)
maho_configure_target(MahoEntryTests)
target_link_libraries(MahoEntryTests PRIVATE Maho::Runtime)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoEntryTests PRIVATE ../Private/MacOS/MacOSEntryPoint.cpp)
endif()
add_test(NAME Runtime.Utf8Arguments COMMAND MahoEntryTests "one two" "中文")
add_test(NAME Runtime.ExitCode COMMAND "${CMAKE_COMMAND}"
    "-DPROGRAM=$<TARGET_FILE:MahoEntryTests>" -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckExit.cmake")

# Run the same state transitions as App Glue without an Android SDK or device.
find_package(Threads REQUIRED)
add_executable(MahoAndroidLifecycleTests AndroidLifecycleTests.cpp)
maho_configure_target(MahoAndroidLifecycleTests)
target_link_libraries(MahoAndroidLifecycleTests PRIVATE Maho::Runtime Threads::Threads)
add_test(NAME Runtime.AndroidLifecycle COMMAND MahoAndroidLifecycleTests)
set_tests_properties(Runtime.AndroidLifecycle PROPERTIES TIMEOUT 15)

add_executable(MahoIOSLifecycleTests IOSLifecycleTests.cpp)
maho_configure_target(MahoIOSLifecycleTests)
target_link_libraries(MahoIOSLifecycleTests PRIVATE Maho::Runtime Threads::Threads)
add_test(NAME Runtime.IOSLifecycle COMMAND MahoIOSLifecycleTests)
set_tests_properties(Runtime.IOSLifecycle PROPERTIES TIMEOUT 15)
