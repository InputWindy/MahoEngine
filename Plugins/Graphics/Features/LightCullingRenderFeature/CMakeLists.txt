# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoLightCullingRenderFeature STATIC EXCLUDE_FROM_ALL
    Private/Lighting.cpp Private/MegaLights.cpp Private/SurfaceInputs.cpp)
add_library(Maho::LightCullingRenderFeature ALIAS MahoLightCullingRenderFeature)
maho_configure_target(MahoLightCullingRenderFeature)
set_target_properties(MahoLightCullingRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoLightCullingRenderFeature PUBLIC Public)
target_link_libraries(MahoLightCullingRenderFeature PUBLIC Maho::GPUDrivenTypes Maho::RenderFramework)
