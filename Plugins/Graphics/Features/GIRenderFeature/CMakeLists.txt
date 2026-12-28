# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoGIRenderFeature STATIC EXCLUDE_FROM_ALL Private/Indirect.cpp)
add_library(Maho::GIRenderFeature ALIAS MahoGIRenderFeature)
maho_configure_target(MahoGIRenderFeature)
set_target_properties(MahoGIRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoGIRenderFeature PUBLIC Public)
target_link_libraries(MahoGIRenderFeature PUBLIC Maho::GPUDrivenTypes Maho::RenderFramework
    PRIVATE Maho::SurfaceCacheInterface)
