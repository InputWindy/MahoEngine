# Copyright (c) 2026 Maho Engine contributors.
# Draw the UI service's immutable packet through RenderFramework, RDG and RHI.
add_library(MahoUIRenderFeatureInterface INTERFACE)
add_library(Maho::UIRenderFeature ALIAS MahoUIRenderFeatureInterface)
target_include_directories(MahoUIRenderFeatureInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoUIRenderFeatureInterface INTERFACE Maho::UI Maho::RenderFramework)

maho_add_plugin(
    NAME MahoUIRenderFeature
    MODULE UIRenderFeature
    DEFAULT
    SOURCES Private/UIRenderFeatureModule.cpp
    PRIVATE_DEPS Maho::UIRenderFeature Maho::Log
)
