# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoSceneInterface INTERFACE)
add_library(Maho::Scene ALIAS MahoSceneInterface)
target_include_directories(MahoSceneInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSceneInterface INTERFACE
    Maho::Core
    Maho::Runtime
    Maho::Math
    Maho::ECS
    Maho::WorldPartition
    Maho::SpatialAccel)

maho_add_plugin(NAME MahoScene MODULE Scene DEFAULT
                SOURCES
                    Private/SceneWorld.cpp
                    Private/SceneModule.cpp
                PRIVATE_DEPS Maho::Scene)
