# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeField STATIC Private/Water.cpp)
add_library(Maho::ComputeField ALIAS ComputeField)
maho_configure_target(ComputeField)
target_include_directories(ComputeField PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")

# Runtime sampling and the wire format need neither an offline importer nor a device.
add_library(ComputeFieldBake STATIC Private/Height.cpp Private/Sampling.cpp)
add_library(Maho::ComputeFieldBake ALIAS ComputeFieldBake)
maho_configure_target(ComputeFieldBake)
target_include_directories(ComputeFieldBake PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/PublicBake")
target_link_libraries(ComputeFieldBake PUBLIC ComputeField Maho::Asset PRIVATE ComputeGraph)
