# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoRenderProxyTypes INTERFACE)
add_library(Maho::RenderProxyTypes ALIAS MahoRenderProxyTypes)
target_include_directories(MahoRenderProxyTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Types")
target_link_libraries(MahoRenderProxyTypes INTERFACE Maho::Math Maho::AssetTypes)
maho_add_gameplay_component(Render Maho::RenderProxyTypes)

add_library(MahoRenderSceneTypes INTERFACE)
add_library(Maho::RenderSceneTypes ALIAS MahoRenderSceneTypes)
target_include_directories(MahoRenderSceneTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/DrawTypes")
target_link_libraries(MahoRenderSceneTypes INTERFACE Maho::RenderProxyTypes)
maho_add_gameplay_backend(RenderScene MahoRenderScene Private Maho::RenderSceneTypes)

add_library(MahoRenderFeature STATIC EXCLUDE_FROM_ALL Private/RenderFeature.cpp)
add_library(Maho::RenderFeature ALIAS MahoRenderFeature)
maho_configure_target(MahoRenderFeature)
set_target_properties(MahoRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoRenderFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoRenderFeature PUBLIC Maho::GameplayFramework Maho::RenderComponent Maho::RenderSceneTypes
    PRIVATE Maho::SceneComponent Maho::RenderScene)

# Per-graph bindings are optional even for tools using the default scene backend.
add_library(MahoRenderSceneGraphics STATIC EXCLUDE_FROM_ALL Private/RenderSceneGraphics.cpp)
add_library(Maho::RenderSceneGraphics ALIAS MahoRenderSceneGraphics)
maho_configure_target(MahoRenderSceneGraphics)
set_target_properties(MahoRenderSceneGraphics PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoRenderSceneGraphics PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public/Graphics")
target_link_libraries(MahoRenderSceneGraphics PUBLIC Maho::RenderSceneTypes PRIVATE Maho::RenderFramework Maho::Asset)
