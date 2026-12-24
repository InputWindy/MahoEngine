# Copyright (c) 2026 Maho Engine contributors.
# Project-side reference Scene Graph plugin (GUID, Hierarchy, Dimensional Transform propagation, Bounds).
# Not part of core engine plugins — projects may link it as a sample, copy & customize its ECS
# components for their own data model, or replace it completely.
add_library(MahoSceneReferenceInterface INTERFACE)
add_library(Maho::SceneReference ALIAS MahoSceneReferenceInterface)
target_include_directories(MahoSceneReferenceInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSceneReferenceInterface INTERFACE
    Maho::Core
    Maho::Runtime
    Maho::Math
    Maho::WorldTypes
    Maho::ECS)

maho_add_plugin(NAME MahoSceneReference MODULE Scene DEFAULT
                SOURCES
                    Private/SceneGraph.cpp
                    Private/SceneModule.cpp
                PRIVATE_DEPS Maho::SceneReference)
