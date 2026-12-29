# Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
# MIT license, see LICENSE.Maho2.txt.
#
# Material plugin: pipeline-extensible typed Material IR, sandbox & `#line` diagnostics,
# deterministic frozen GPU parameter layout, dynamic-capacity unified `MaterialParamSSBO`,
# three-axis template registration (`IMaterialVertexFactory`, `IMaterialShadingModel`,
# `IMaterialPassTemplate`), two-level SPIR-V DDC, and Runtime/Async compilation + hot-reload.
#
# Architectural guarantees:
#   - Zero third-party dependencies (zero shaderc, zero Vulkan headers).
#   - Pure-CPU half works cleanly without `RHI`, `RDG`, `ShaderCompiler`, `VFS`, `Reflect`, or `Archive`.
#   - Material owns the geometry contract. RDG only sees typed resources.

add_library(MahoMaterialInterface INTERFACE)
add_library(Maho::Material ALIAS MahoMaterialInterface)
add_library(MahoSurfaceDocument INTERFACE)
add_library(Maho::SurfaceDocument ALIAS MahoSurfaceDocument)
target_include_directories(MahoSurfaceDocument INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSurfaceDocument INTERFACE Maho::AssetTypes)
add_library(MahoSurfaceAsset INTERFACE)
add_library(Maho::SurfaceAsset ALIAS MahoSurfaceAsset)
target_link_libraries(MahoSurfaceAsset INTERFACE Maho::SurfaceDocument Maho::Asset)
target_link_libraries(MahoMaterialInterface INTERFACE Maho::SurfaceDocument)
target_include_directories(MahoMaterialInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoMaterialInterface INTERFACE
    Maho::Core
    Maho::Math
    Maho::RHI
    Maho::RDG
    Maho::ShaderCompiler
)

# Optional, synchronous surface baking before meshlet generation. Assets
# and author functions need no Material service or graphics device.
add_library(MahoMaterialBaking INTERFACE)
add_library(Maho::MaterialBaking ALIAS MahoMaterialBaking)
target_include_directories(MahoMaterialBaking INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoMaterialBaking INTERFACE Maho::Asset)

maho_add_plugin(
    NAME MahoMaterial
    MODULE Material
    DEFAULT
    SOURCES
        Private/MaterialCodec.cpp
        Private/MaterialDDC.cpp
        Private/MaterialGlslEmitter.cpp
        Private/MaterialModule.cpp
        Private/MaterialParamBuffer.cpp
        Private/MaterialShaderMap.cpp
        Private/MaterialStaticAnalyzer.cpp
        Private/MaterialTemplate.cpp
    PRIVATE_DEPS
        Maho::Material
        Maho::Runtime
        Maho::Log
        Maho::Reflect
        Maho::Archive
        Maho::VFS
)
