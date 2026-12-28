# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoForwardRenderFeature STATIC EXCLUDE_FROM_ALL
    Private/Scene.cpp Private/Mobile.cpp Private/ForwardPlus.cpp Private/Lighting.cpp)
add_library(Maho::ForwardRenderFeature ALIAS MahoForwardRenderFeature)
maho_configure_target(MahoForwardRenderFeature)
set_target_properties(MahoForwardRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoForwardRenderFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
# Link the chosen shadow bindings/producer separately. No dependency on deferred rendering.
target_link_libraries(MahoForwardRenderFeature PUBLIC Maho::RenderFramework Maho::ShadowRenderFeature
    Maho::Material Maho::RenderProxyTypes)

# Optional adapter. Projects that do not build a pyramid need no HZB headers,
# shaders, libraries or dispatch requirements in the forward renderer.
add_library(MahoForwardHZB INTERFACE)
add_library(Maho::ForwardHZB ALIAS MahoForwardHZB)
target_link_libraries(MahoForwardHZB INTERFACE Maho::ForwardRenderFeature Maho::HZBRenderFeature)
