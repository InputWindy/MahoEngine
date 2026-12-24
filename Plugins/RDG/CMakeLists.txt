# Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
# MIT license, see LICENSE.Maho2.txt.
#
# RDG plugin: pure flat Render Dependency Graph (`Maho::RDG`) plus default implementation (`MahoRDG`).
#
# Architectural guarantees:
#   - Zero third-party dependencies (no Vulkan, no shaderc, no Math, no Animation, no Window).
#   - All rendering domains (2D sprites, declarative UI, mobile forward 3D, PC GPU-driven) declare
#     work through the same `IRDGBuilder` / `IRDGService` contract.
#   - Shader compilation is decoupled into the optional `ShaderCompiler` plugin.

add_library(MahoRDGInterface INTERFACE)
add_library(Maho::RDG ALIAS MahoRDGInterface)
target_include_directories(MahoRDGInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoRDGInterface INTERFACE Maho::Core Maho::Runtime Maho::RHI)

maho_add_plugin(
    NAME MahoRDG
    MODULE RDG
    DEFAULT
    SOURCES
        Private/RDGBuilder.cpp
        Private/RDGModule.cpp
    PRIVATE_DEPS
        Maho::RDG
        Maho::Log
)
