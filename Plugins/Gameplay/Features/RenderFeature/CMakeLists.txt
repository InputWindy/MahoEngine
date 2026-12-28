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

# Explicit composition only. Neither standalone feature depends on the other.
add_library(MahoAnimationSkin STATIC EXCLUDE_FROM_ALL Private/AnimationSkin.cpp)
add_library(Maho::AnimationSkin ALIAS MahoAnimationSkin)
maho_configure_target(MahoAnimationSkin)
set_target_properties(MahoAnimationSkin PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoAnimationSkin PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public/AnimationSkin")
target_link_libraries(MahoAnimationSkin PUBLIC Maho::AnimationFeature Maho::RenderFeature)

# Snapshot consumers may run after the gameplay world has gone away.
add_library(MahoAnimationSkinGPUDriven INTERFACE)
add_library(Maho::AnimationSkinGPUDriven ALIAS MahoAnimationSkinGPUDriven)
target_include_directories(MahoAnimationSkinGPUDriven INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/SkinGraphics")
target_link_libraries(MahoAnimationSkinGPUDriven INTERFACE Maho::GPUDrivenTypes)

# Per-graph bindings are optional even for tools using the default scene backend.
add_library(MahoRenderSceneGraphics STATIC EXCLUDE_FROM_ALL Private/RenderSceneGraphics.cpp)
add_library(Maho::RenderSceneGraphics ALIAS MahoRenderSceneGraphics)
maho_configure_target(MahoRenderSceneGraphics)
set_target_properties(MahoRenderSceneGraphics PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoRenderSceneGraphics PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public/Graphics")
target_link_libraries(MahoRenderSceneGraphics PUBLIC Maho::RenderSceneTypes PRIVATE Maho::RenderFramework Maho::Asset)
