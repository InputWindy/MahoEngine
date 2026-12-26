# Copyright (c) 2026 Maho Engine contributors.
# Independent multi-user authoring spatial lease & atomic CAS revision plugin.
# Omitted from runtime game builds via `maho_link_plugins` unless authoring/collab is needed.
add_library(MahoSpatialLeaseInterface INTERFACE)
add_library(Maho::SpatialLease ALIAS MahoSpatialLeaseInterface)
target_include_directories(MahoSpatialLeaseInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSpatialLeaseInterface INTERFACE Maho::Core Maho::Math Maho::EntityTypes)

maho_add_plugin(NAME MahoSpatialLease MODULE SpatialLease DEFAULT
                SOURCES Private/SpatialLeaseModule.cpp
                PRIVATE_DEPS Maho::SpatialLease)
