# EntryPoint.cpp is compiled per application so it sees the host's manifest.
# Development shares worker TLS, type tokens and resident scheduling code
# across the executable and unloadable plugins.
find_package(Threads REQUIRED)
set(MAHO_ASYNC_SOURCE "" CACHE FILEPATH "Project source defining Maho::CreateAsyncHost")
set(_async Private/Async/Async.cpp)
if(MAHO_ASYNC_SOURCE)
    set(_async "${MAHO_ASYNC_SOURCE}")
endif()
set(_runtime_kind STATIC)
if(MAHO_MODULAR)
    set(_runtime_kind SHARED)
endif()
add_library(MahoRuntime ${_runtime_kind}
    "${_async}"
    Private/Async/AccessLedger.cpp
    Private/Async/TaskGraph.cpp
    Private/Async/TaskTrace.cpp
    Private/Async/ThreadedServer.cpp
    Private/Async/TypeToken.cpp
    Private/Async/WorkerPool.cpp)
add_library(Maho::Runtime ALIAS MahoRuntime)
maho_configure_target(MahoRuntime)
maho_generate_export_header(MahoRuntime Runtime)
target_include_directories(MahoRuntime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoRuntime PUBLIC Maho::BuildConfig Maho::Core PRIVATE Threads::Threads)
if(BUILD_TESTING AND NOT MAHO_MOBILE)
    add_subdirectory(Tests)
endif()
