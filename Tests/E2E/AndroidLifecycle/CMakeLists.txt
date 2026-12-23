if(NOT ANDROID)
    message(FATAL_ERROR "AndroidLifecycle requires an Android preset")
endif()

# Keep test-only binaries and the APK out of the release collection directory.
set(MAHO_BIN_DIR "${CMAKE_BINARY_DIR}/Binaries")
set(MAHO_PACKAGE_DIR "${CMAKE_BINARY_DIR}/Packages")
maho_add_application(NAME AndroidLifecycle SOURCES Main.cpp IDENTIFIER org.maho.lifecycle)
