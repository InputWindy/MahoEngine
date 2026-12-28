# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoSpriteRenderFeature STATIC EXCLUDE_FROM_ALL Private/SpriteRenderFeature.cpp Private/AuthoredUnlit.cpp)
add_library(Maho::SpriteRenderFeature ALIAS MahoSpriteRenderFeature)
maho_configure_target(MahoSpriteRenderFeature)
set_target_properties(MahoSpriteRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoSpriteRenderFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSpriteRenderFeature PUBLIC Maho::RenderFramework Maho::RenderProxyTypes)

# Optional CSM plane receiver. The unlit renderer has no shadow headers or
# linkage. Projects choose the sampling-only or live depth producer separately.
add_library(MahoSpriteCSM STATIC EXCLUDE_FROM_ALL Private/SpriteCSM.cpp Private/AuthoredPlane.cpp)
add_library(Maho::SpriteCSM ALIAS MahoSpriteCSM)
maho_configure_target(MahoSpriteCSM)
set_target_properties(MahoSpriteCSM PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoSpriteCSM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSpriteCSM PUBLIC Maho::CascadedShadowBindings Maho::RenderFramework Maho::RenderProxyTypes)
