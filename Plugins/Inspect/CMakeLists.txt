# Copyright (c) 2026 Maho Engine contributors.
# Agent-First Observability & Introspection plugin (`Inspect` logical module).
#
# Architectural boundaries (R0-1 / R1):
#   - Zero third-party dependencies, zero platform SDK headers, zero GUI/Editor coupling.
#   - Public header interface (`Maho::Inspect`) carries ONLY Core + Runtime/Async value types.
#   - Default implementation (`MahoInspect`) links header-only public interfaces of optional
#     subsystems (Log, Reflect, RHI, RDG, Material, Asset, ECS, Scene, SpatialAccel, WorldPartition,
#     Input, UI) and queries every service dynamically via `FServiceRegistry::Acquire<T>()`,
#     degrading cleanly when any subset of plugins is omitted.

add_library(MahoInspectInterface INTERFACE)
add_library(Maho::Inspect ALIAS MahoInspectInterface)
target_include_directories(MahoInspectInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoInspectInterface INTERFACE Maho::Core Maho::Runtime)

maho_add_plugin(
    NAME MahoInspect
    MODULE Inspect
    DEFAULT
    SOURCES
        Private/InspectJson.h
        Private/InspectPng.h
        Private/InspectReflectBridge.h
        Private/InspectModule.cpp
    PRIVATE_DEPS
        Maho::Inspect
        Maho::Runtime
        Maho::Log
        Maho::Reflect
        Maho::Math
        Maho::WorldTypes
        Maho::Asset
        Maho::RHI
        Maho::RDG
        Maho::Material
        Maho::ECS
        Maho::Scene
        Maho::SpatialAccel
        Maho::WorldPartition
        Maho::Input
        Maho::UI
)
