# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeAsset INTERFACE)
add_library(Maho::ComputeAsset ALIAS ComputeAsset)
target_include_directories(ComputeAsset INTERFACE Public)
target_link_libraries(ComputeAsset INTERFACE Maho::Asset Maho::ComputeGraph)
