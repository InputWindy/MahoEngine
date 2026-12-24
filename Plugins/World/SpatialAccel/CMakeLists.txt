# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoSpatialAccelInterface INTERFACE)
add_library(Maho::SpatialAccel ALIAS MahoSpatialAccelInterface)
target_include_directories(MahoSpatialAccelInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSpatialAccelInterface INTERFACE Maho::Core Maho::Math Maho::WorldTypes)

maho_add_plugin(NAME MahoSpatialAccel MODULE SpatialAccel DEFAULT
                SOURCES Private/SpatialAccelModule.cpp
                PRIVATE_DEPS Maho::SpatialAccel)
