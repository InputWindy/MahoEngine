# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoGPUDrivenTypes INTERFACE)
add_library(Maho::GPUDrivenTypes ALIAS MahoGPUDrivenTypes)
target_include_directories(MahoGPUDrivenTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoGPUDrivenTypes INTERFACE Maho::RenderSceneTypes Maho::Asset Maho::Material
    Maho::ShadowImage Maho::SurfaceCacheTypes)

# The CPU producer needs neither the graphics driver nor an ECS world.
add_library(MahoGPUDrivenBackend STATIC EXCLUDE_FROM_ALL
    Private/Backend.cpp Private/VirtualGeometryBackend.cpp Private/Hierarchy.cpp)
add_library(Maho::GPUDrivenBackend ALIAS MahoGPUDrivenBackend)
maho_configure_target(MahoGPUDrivenBackend)
set_target_properties(MahoGPUDrivenBackend PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoGPUDrivenBackend PUBLIC Maho::GPUDrivenTypes Maho::Runtime Maho::VFS
    PRIVATE Maho::RenderSceneGraphics Maho::RenderScene Maho::SpatialAccel Maho::NanoMesh Maho::StreamingCore)

# Consumers of prepared scenes need not link the default implementation.
add_library(MahoGPUDrivenRenderFeature STATIC EXCLUDE_FROM_ALL
    Private/GPUDrivenRenderFeature.cpp Private/Programs.cpp Private/Occlusion.cpp
    Private/VirtualGeometry.cpp Private/Lighting.cpp Private/Visibility.cpp)
add_library(Maho::GPUDrivenRenderFeature ALIAS MahoGPUDrivenRenderFeature)
maho_configure_target(MahoGPUDrivenRenderFeature)
set_target_properties(MahoGPUDrivenRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoGPUDrivenRenderFeature PUBLIC Maho::GPUDrivenTypes Maho::RenderFramework
    Maho::ShadowRenderFeature PRIVATE Maho::RenderSceneGraphics Maho::NanoMeshTypes)

# Optional adapter from prepared GPU Driven geometry to VSM caster streams.
add_library(MahoGPUDrivenShadowCasters STATIC EXCLUDE_FROM_ALL Private/ShadowCasters.cpp)
add_library(Maho::GPUDrivenShadowCasters ALIAS MahoGPUDrivenShadowCasters)
maho_configure_target(MahoGPUDrivenShadowCasters)
set_target_properties(MahoGPUDrivenShadowCasters PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoGPUDrivenShadowCasters PUBLIC Maho::GPUDrivenTypes Maho::VirtualShadowMapTypes
    PRIVATE Maho::RenderFramework Maho::NanoMeshTypes)

# The CSM adapter accepts the same prepared CPU scene. No live deferred
# renderer, virtual page library, or bindless registration is needed.
add_library(MahoGPUDrivenCascadeCasters STATIC EXCLUDE_FROM_ALL Private/CascadeCasters.cpp)
add_library(Maho::GPUDrivenCascadeCasters ALIAS MahoGPUDrivenCascadeCasters)
maho_configure_target(MahoGPUDrivenCascadeCasters)
set_target_properties(MahoGPUDrivenCascadeCasters PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoGPUDrivenCascadeCasters PUBLIC Maho::GPUDrivenTypes PRIVATE Maho::RenderFramework)
