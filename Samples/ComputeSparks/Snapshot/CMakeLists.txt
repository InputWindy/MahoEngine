# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeSparkSnapshot STATIC Private/Snapshot.cpp)
maho_configure_target(ComputeSparkSnapshot)
target_include_directories(ComputeSparkSnapshot PUBLIC Public)
target_link_libraries(ComputeSparkSnapshot PUBLIC ComputeSparks Maho::Asset)
