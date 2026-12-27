# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoPostProcessRenderFeature STATIC EXCLUDE_FROM_ALL Private/PostProcessRenderFeature.cpp
    Private/Lightweight.cpp Private/Mobile.cpp)
add_library(Maho::PostProcessRenderFeature ALIAS MahoPostProcessRenderFeature)
maho_configure_target(MahoPostProcessRenderFeature)
set_target_properties(MahoPostProcessRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoPostProcessRenderFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoPostProcessRenderFeature PUBLIC Maho::RenderFramework)
