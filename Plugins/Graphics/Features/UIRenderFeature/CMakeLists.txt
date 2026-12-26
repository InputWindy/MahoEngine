# Copyright (c) 2026 Maho Engine contributors.
# Pure draw consumer. Neither the UI backend nor Gameplay is required.
add_library(MahoUIRenderFeature STATIC EXCLUDE_FROM_ALL Private/UIRenderFeature.cpp)
add_library(Maho::UIRenderFeature ALIAS MahoUIRenderFeature)
maho_configure_target(MahoUIRenderFeature)
set_target_properties(MahoUIRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoUIRenderFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoUIRenderFeature PUBLIC Maho::RenderFramework Maho::UIDrawTypes)
