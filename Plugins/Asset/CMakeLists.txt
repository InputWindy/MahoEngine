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
