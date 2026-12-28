# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoTemporalRenderFeature STATIC EXCLUDE_FROM_ALL Private/TemporalRenderFeature.cpp Private/History.cpp)
add_library(Maho::TemporalRenderFeature ALIAS MahoTemporalRenderFeature)
maho_configure_target(MahoTemporalRenderFeature)
set_target_properties(MahoTemporalRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoTemporalRenderFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoTemporalRenderFeature PUBLIC Maho::RenderFramework PRIVATE Maho::Math)
