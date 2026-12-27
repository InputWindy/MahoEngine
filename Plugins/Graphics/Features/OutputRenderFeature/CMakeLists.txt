# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoOutputRenderFeature STATIC EXCLUDE_FROM_ALL Private/OutputRenderFeature.cpp)
add_library(Maho::OutputRenderFeature ALIAS MahoOutputRenderFeature)
maho_configure_target(MahoOutputRenderFeature)
set_target_properties(MahoOutputRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoOutputRenderFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoOutputRenderFeature PUBLIC Maho::RenderFramework)
