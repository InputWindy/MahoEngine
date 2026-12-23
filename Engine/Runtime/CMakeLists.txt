# No DLL, executable, global context, frame loop or default plugin list.
add_library(MahoRuntime INTERFACE)
add_library(Maho::Runtime ALIAS MahoRuntime)
target_include_directories(MahoRuntime INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoRuntime INTERFACE Maho::BuildConfig Maho::Core)
if(BUILD_TESTING AND NOT MAHO_MOBILE)
    add_subdirectory(Tests)
endif()
