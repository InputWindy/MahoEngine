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
    Private/HAL/MemoryMappedFile.cpp
    Private/HAL/Process.cpp
    Private/HAL/Thread.cpp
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
    target_sources(MahoCore PRIVATE Private/HAL/Windows/Paths.cpp Private/HAL/Windows/System.cpp)
    target_compile_definitions(MahoCore PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(MahoCore PRIVATE advapi32 psapi shell32 ole32 uuid)
elseif(APPLE)
    target_sources(MahoCore PRIVATE Private/HAL/Apple/Paths.mm Private/HAL/Apple/System.cpp)
    target_link_libraries(MahoCore PRIVATE "-framework Foundation")
else()
    target_sources(MahoCore PRIVATE Private/HAL/${MAHO_PLATFORM}/Paths.cpp Private/HAL/Posix/System.cpp)
    if(ANDROID)
        target_link_libraries(MahoCore PRIVATE log)
    else()
        find_package(Threads REQUIRED)
        target_link_libraries(MahoCore PRIVATE Threads::Threads)
    endif()
endif()
if(BUILD_TESTING AND NOT MAHO_MOBILE)
    add_subdirectory(Tests)
endif()
