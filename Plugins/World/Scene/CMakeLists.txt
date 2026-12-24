# Copyright (c) 2026 Maho Engine contributors.
# Pure Scene Graph, Identity & Dimensional Transform propagation mechanism.
# Zero WorldPartition or SpatialAccel compile/runtime dependency (depends on Core + Runtime + Math + WorldTypes + ECS only).
add_library(MahoSceneInterface INTERFACE)
add_library(Maho::Scene ALIAS MahoSceneInterface)
target_include_directories(MahoSceneInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSceneInterface INTERFACE
    Maho::Core
    Maho::Runtime
    Maho::Math
    Maho::WorldTypes
    Maho::ECS)

maho_add_plugin(NAME MahoScene MODULE Scene DEFAULT
                SOURCES
                    Private/SceneGraph.cpp
                    Private/SceneModule.cpp
                PRIVATE_DEPS Maho::Scene)
