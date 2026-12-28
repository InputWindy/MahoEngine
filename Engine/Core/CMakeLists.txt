set(_kind STATIC)
set(MAHO_MALLOC_SOURCE "" CACHE FILEPATH "Project source defining Maho::Detail::GetMallocBackend in Core")
set(_allocator Private/Memory/DefaultBackend.cpp)
if(MAHO_MALLOC_SOURCE)
    if(NOT EXISTS "${MAHO_MALLOC_SOURCE}" OR IS_DIRECTORY "${MAHO_MALLOC_SOURCE}" OR MAHO_MALLOC_SOURCE MATCHES ";")
        message(FATAL_ERROR "MAHO_MALLOC_SOURCE must name one backend source file")
    endif()
    set(_allocator "${MAHO_MALLOC_SOURCE}")
endif()
if(MAHO_MODULAR)
    set(_kind SHARED)
endif()
add_library(MahoCore ${_kind}
    Private/Diagnostics/Assertion.cpp
    Private/Diagnostics/Exception.cpp
    Private/Diagnostics/Fatal.cpp
    Private/HAL/ApplicationDirectory.cpp
    Private/HAL/CPUFeatures.cpp
    Private/HAL/Debug.cpp
    Private/HAL/DirectoryWatcher.cpp
    Private/HAL/DynamicLibrary.cpp
    Private/HAL/Environment.cpp
    Private/HAL/Input.cpp
    Private/HAL/MemoryMappedFile.cpp
    Private/HAL/Network.cpp
    Private/HAL/NetworkNative.cpp
    Private/HAL/NetworkWaiter.cpp
    Private/HAL/Process.cpp
    Private/HAL/Thread.cpp
    Private/HAL/Window.cpp
    Private/HAL/WindowSurface.cpp
    Private/Memory/Memory.cpp
    "${_allocator}"
    Private/Module/Module.cpp
    Private/Module/ServiceRegistry.cpp)
add_library(Maho::Core ALIAS MahoCore)
maho_configure_target(MahoCore)
maho_generate_export_header(MahoCore Core)
target_include_directories(MahoCore PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoCore PUBLIC Maho::BuildConfig PRIVATE ${CMAKE_DL_LIBS})
if(WIN32)
    target_sources(MahoCore PRIVATE Private/HAL/Windows/Paths.cpp Private/HAL/Windows/System.cpp
        Private/HAL/Windows/Window.cpp Private/HAL/Windows/Input.cpp)
    target_compile_definitions(MahoCore PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(MahoCore PRIVATE advapi32 psapi shell32 ole32 uuid user32 imm32 windowsapp ws2_32)
elseif(APPLE)
    target_sources(MahoCore PRIVATE Private/HAL/Apple/Paths.mm Private/HAL/Apple/System.cpp)
    target_sources(MahoCore PRIVATE Private/HAL/Apple/Input.mm)
    set_source_files_properties(Private/HAL/Apple/Input.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(MahoCore PRIVATE "-framework Foundation" "-framework QuartzCore" "-framework GameController" "-framework CoreHaptics")
    if(MAHO_MOBILE)
        target_sources(MahoCore PRIVATE Private/HAL/Apple/IOSWindow.mm)
        set_source_files_properties(Private/HAL/Apple/IOSWindow.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(MahoCore PRIVATE "-framework UIKit" "-framework CoreMotion")
    else()
        target_sources(MahoCore PRIVATE Private/HAL/Apple/Window.mm)
        set_source_files_properties(Private/HAL/Apple/Window.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(MahoCore PRIVATE "-framework AppKit" "-framework CoreGraphics")
    endif()
else()
    target_sources(MahoCore PRIVATE Private/HAL/${MAHO_PLATFORM}/Paths.cpp Private/HAL/Posix/System.cpp)
    if(ANDROID)
        target_sources(MahoCore PRIVATE Private/HAL/Android/Window.cpp Private/HAL/Android/Input.cpp)
        target_link_libraries(MahoCore PRIVATE log android)
    else()
        find_package(Threads REQUIRED)
        find_package(X11 REQUIRED COMPONENTS Xi Xrandr)
        target_sources(MahoCore PRIVATE Private/HAL/Linux/Window.cpp Private/HAL/Linux/Input.cpp)
        target_link_libraries(MahoCore PRIVATE Threads::Threads X11::X11 X11::Xi X11::Xrandr)
    endif()
endif()
if(BUILD_TESTING AND NOT MAHO_MOBILE)
    add_subdirectory(Tests)
endif()
