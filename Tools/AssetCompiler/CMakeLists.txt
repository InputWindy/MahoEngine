# Copyright (c) 2026 Maho Engine contributors.
# Offline single-pass DCC -> `.masset` / `.mpak` Asset Compiler (host tool + reusable static library).
#
# Strict isolation guarantee (R0-1):
#   - Built ONLY on desktop hosts (never on Android/iOS runtimes).
#   - All DCC third-party libraries (`Maho::ThirdParty::OfflineDCC`) are linked PRIVATE to
#     `MahoAssetCompilerLib` and never leak into runtime plugins or game binaries.

include(MahoThirdParty)
maho_ensure_offline_dcc_deps()
option(MAHO_ASSET_MATERIALX "Build the offline MaterialX surface translator" ON)

add_library(MahoAssetCompilerLib STATIC
    Private/CompilerInternal.h
    Private/AssetCompilerCore.cpp
    Private/TextureCompiler.cpp
    Private/MeshCompiler.cpp
    Private/AudioCompiler.cpp
    Private/DataAssetCompiler.cpp
    Private/MaterialX/Compiler.cpp
    Private/MaterialXAsset.cpp
)
add_library(Maho::AssetCompiler ALIAS MahoAssetCompilerLib)
maho_configure_target(MahoAssetCompilerLib)
target_include_directories(MahoAssetCompilerLib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAssetCompilerLib
    PUBLIC
        Maho::Asset
        Maho::SurfaceDocument
    PRIVATE
        Maho::ThirdParty::OfflineDCC
)
target_compile_definitions(MahoAssetCompilerLib PRIVATE MAHO_ASSET_MATERIALX=$<BOOL:${MAHO_ASSET_MATERIALX}>)
if(MAHO_ASSET_MATERIALX)
    include(Private/MaterialX/Dependencies.cmake)
    maho_materialx_dependencies()
    target_sources(MahoAssetCompilerLib PRIVATE Private/MaterialX/Operations.cpp Private/MaterialX/Surface.cpp)
    target_link_libraries(MahoAssetCompilerLib PRIVATE Maho::OfflineMaterialX)
endif()

add_executable(MahoAssetCompiler Private/Main.cpp)
maho_configure_target(MahoAssetCompiler)
target_link_libraries(MahoAssetCompiler PRIVATE Maho::AssetCompiler)
if(MAHO_ASSET_MATERIALX)
    maho_materialx_notices(MahoAssetCompiler)
endif()
