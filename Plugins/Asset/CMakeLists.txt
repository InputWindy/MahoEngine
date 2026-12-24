# Copyright (c) 2026 Maho Engine contributors.
# Runtime Asset Streaming plugin (`Asset` logical module).
#
# Third-party isolation (R0-1):
#   - `Maho::Asset` is header-only and carries zero third-party includes.
#   - `Maho::ThirdParty::LZ4` is linked PRIVATE to `MahoAsset` only.
#   - Offline DCC libraries (assimp, stb, dr_libs, meshoptimizer, bc7enc_rdo, astc-encoder)
#     are NEVER linked here; they live exclusively in `Tools/AssetCompiler`.

include(MahoThirdParty)
maho_ensure_lz4()

add_library(MahoAssetInterface INTERFACE)
add_library(Maho::Asset ALIAS MahoAssetInterface)
target_include_directories(MahoAssetInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAssetInterface INTERFACE Maho::Core Maho::Runtime)

maho_add_plugin(
    NAME MahoAsset
    MODULE Asset
    DEFAULT
    SOURCES
        Private/AssetModule.cpp
        Private/AssetCodec.h
    PRIVATE_DEPS
        Maho::Asset
        Maho::VFS
        Maho::Log
        Maho::Runtime
        Maho::ThirdParty::LZ4
)
