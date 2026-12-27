# Adapted from Maho2 SurfaceCache (73e19235e358). See LICENSE.Maho2.txt.
add_library(MahoSurfaceCacheTypes INTERFACE)
add_library(Maho::SurfaceCacheTypes ALIAS MahoSurfaceCacheTypes)
target_include_directories(MahoSurfaceCacheTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSurfaceCacheTypes INTERFACE Maho::Math Maho::RDG)

add_library(MahoSurfaceCacheInterface INTERFACE)
add_library(Maho::SurfaceCacheInterface ALIAS MahoSurfaceCacheInterface)
target_link_libraries(MahoSurfaceCacheInterface INTERFACE Maho::SurfaceCacheTypes Maho::RenderFramework)

add_library(MahoSurfaceCache STATIC EXCLUDE_FROM_ALL Private/Capture.cpp Private/SurfaceCache.cpp Private/ScreenSpace.cpp)
add_library(Maho::SurfaceCache ALIAS MahoSurfaceCache)
maho_configure_target(MahoSurfaceCache)
set_target_properties(MahoSurfaceCache PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoSurfaceCache PUBLIC Maho::SurfaceCacheInterface PRIVATE Maho::StreamingCore)
