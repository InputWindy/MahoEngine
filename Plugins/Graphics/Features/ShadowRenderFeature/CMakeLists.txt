# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoShadowImage INTERFACE)
add_library(Maho::ShadowImage ALIAS MahoShadowImage)
target_include_directories(MahoShadowImage INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoShadowImage INTERFACE Maho::RDG)

add_library(MahoShadowRenderFeature INTERFACE)
add_library(Maho::ShadowRenderFeature ALIAS MahoShadowRenderFeature)

# Keep the CSM-only path free of virtual sampling code and page producers.
function(maho_add_shadow_target name source)
    add_library(Maho${name} STATIC EXCLUDE_FROM_ALL Private/${source}.cpp)
    add_library(Maho::${name} ALIAS Maho${name})
    maho_configure_target(Maho${name})
    set_target_properties(Maho${name} PROPERTIES POSITION_INDEPENDENT_CODE ON)
endfunction()

target_link_libraries(MahoShadowRenderFeature INTERFACE Maho::ShadowImage Maho::RenderFramework)
maho_add_shadow_target(CascadedShadowBindings CSMSampling)
target_link_libraries(MahoCascadedShadowBindings PUBLIC Maho::ShadowRenderFeature PRIVATE Maho::Math)
maho_add_shadow_target(CascadedShadowBackend CascadeDepth)
target_sources(MahoCascadedShadowBackend PRIVATE Private/CascadeProjection.cpp)
target_link_libraries(MahoCascadedShadowBackend PUBLIC Maho::CascadedShadowBindings PRIVATE Maho::Math Maho::Material)
maho_add_shadow_target(VirtualShadowBindings VirtualSampling)
target_link_libraries(MahoVirtualShadowBindings PUBLIC Maho::ShadowRenderFeature Maho::VirtualShadowMapTypes PRIVATE Maho::VirtualShadowSampling)
maho_add_shadow_target(VirtualShadowBackend VSM)
target_link_libraries(MahoVirtualShadowBackend PUBLIC Maho::VirtualShadowBindings Maho::VirtualShadowMapInterface
    PRIVATE Maho::Math)
