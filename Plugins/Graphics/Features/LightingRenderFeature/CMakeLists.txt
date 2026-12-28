# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoLightingRenderFeature STATIC EXCLUDE_FROM_ALL Private/LightingResolve.cpp)
maho_configure_target(MahoLightingRenderFeature)
set_target_properties(MahoLightingRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(Maho::LightingRenderFeature ALIAS MahoLightingRenderFeature)
target_include_directories(MahoLightingRenderFeature PUBLIC Public)
target_link_libraries(MahoLightingRenderFeature PUBLIC Maho::LightCullingRenderFeature
    Maho::GIRenderFeature Maho::ShadowRenderFeature)
