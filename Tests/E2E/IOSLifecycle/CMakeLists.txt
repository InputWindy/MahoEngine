if(NOT MAHO_PLATFORM STREQUAL "IOS")
    message(FATAL_ERROR "IOSLifecycle requires an iOS device or simulator preset")
endif()

# Never include this probe in the application release collection.
set(MAHO_BIN_DIR "${CMAKE_BINARY_DIR}/Binaries")
set(MAHO_PACKAGE_DIR "${CMAKE_BINARY_DIR}/Packages")
maho_add_application(NAME IOSLifecycle SOURCES Main.mm IDENTIFIER org.maho.ioslifecycle)
