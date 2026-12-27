# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoGPUDrivenTypes INTERFACE)
add_library(Maho::GPUDrivenTypes ALIAS MahoGPUDrivenTypes)
target_include_directories(MahoGPUDrivenTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoGPUDrivenTypes INTERFACE Maho::RenderSceneTypes Maho::Asset Maho::Material
    Maho::ShadowImage Maho::SurfaceCacheTypes Maho::HZBTypes)

# The CPU producer needs neither the graphics driver nor an ECS world.
add_library(MahoGPUDrivenBackend STATIC EXCLUDE_FROM_ALL
    Private/Backend.cpp Private/VirtualGeometryBackend.cpp Private/Hierarchy.cpp)
add_library(Maho::GPUDrivenBackend ALIAS MahoGPUDrivenBackend)
maho_configure_target(MahoGPUDrivenBackend)
set_target_properties(MahoGPUDrivenBackend PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoGPUDrivenBackend PUBLIC Maho::GPUDrivenTypes Maho::Runtime Maho::VFS
    PRIVATE Maho::RenderSceneGraphics Maho::RenderScene Maho::SpatialAccel Maho::NanoMesh Maho::StreamingCore)

# Only the resident owner registers material variants.
add_library(MahoGeometryRenderFeature STATIC EXCLUDE_FROM_ALL
    Private/GeometryRenderFeature.cpp Private/Programs.cpp)
add_library(Maho::GeometryRenderFeature ALIAS MahoGeometryRenderFeature)
maho_configure_target(MahoGeometryRenderFeature)
set_target_properties(MahoGeometryRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoGeometryRenderFeature PUBLIC Maho::GPUDrivenTypes Maho::RenderFramework
    Maho::TranslucencyRenderFeature Maho::MaterialResolveRenderFeature
    PRIVATE Maho::RenderSceneGraphics Maho::NanoMeshTypes)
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
