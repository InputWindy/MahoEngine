# Adapted from Maho2 (73e19235), copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
add_library(MahoSpatialAccelInterface INTERFACE)
add_library(Maho::SpatialAccel ALIAS MahoSpatialAccelInterface)
target_include_directories(MahoSpatialAccelInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSpatialAccelInterface INTERFACE Maho::Core Maho::Math)

maho_add_plugin(NAME MahoSpatialAccel MODULE SpatialAccel DEFAULT
                SOURCES Private/SpatialAccelModule.cpp
                PRIVATE_DEPS Maho::SpatialAccel)
