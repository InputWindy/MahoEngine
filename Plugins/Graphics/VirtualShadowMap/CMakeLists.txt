# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoVirtualShadowMapTypes INTERFACE)
add_library(Maho::VirtualShadowMapTypes ALIAS MahoVirtualShadowMapTypes)
target_include_directories(MahoVirtualShadowMapTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoVirtualShadowMapTypes INTERFACE Maho::RDG)

add_library(MahoVirtualShadowMapInterface INTERFACE)
add_library(Maho::VirtualShadowMapInterface ALIAS MahoVirtualShadowMapInterface)
target_link_libraries(MahoVirtualShadowMapInterface INTERFACE Maho::VirtualShadowMapTypes Maho::RenderFramework)

add_library(MahoVirtualShadowMap STATIC EXCLUDE_FROM_ALL
    Private/VirtualShadowMap.cpp Private/LiveShadowMap.cpp Private/PageRaster.cpp)
add_library(Maho::VirtualShadowMap ALIAS MahoVirtualShadowMap)
maho_configure_target(MahoVirtualShadowMap)
set_target_properties(MahoVirtualShadowMap PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoVirtualShadowMap PUBLIC Maho::VirtualShadowMapInterface
    PRIVATE Maho::StreamingCore)
