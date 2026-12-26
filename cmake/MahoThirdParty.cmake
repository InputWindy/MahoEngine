# Copyright (c) 2026 Maho Engine contributors.
# Approved third-party dependency fetcher & target wrappers.
#
# Isolation guarantees (R0-1):
#   - `maho_ensure_lua54()`: pure ANSI C Lua 5.4.7 VM (MIT), approved strictly as the PRIVATE
#     implementation dependency of the default `Plugins/Gameplay/Features/ScriptFeature/Backends/Lua54` backend.
#   - `maho_ensure_miniaudio()`: single-header C audio playback library (MIT-0 / Public Domain),
#     approved strictly for `Plugins/Gameplay/Features/AudioFeature/Backends` private device backend (analogous to Vulkan in RHI).
#   - `maho_ensure_lz4()`: tiny C library (BSD-2-Clause), permitted in both runtime (`MahoAsset`)
#     and offline `Tools/AssetCompiler` for streaming chunk decompression/compression.
#   - `maho_ensure_offline_dcc_deps()`: strictly offline-only (`Tools/AssetCompiler`), NEVER linked
#     into game runtimes or mobile clients:
#       * assimp         (BSD-3-Clause) — glTF 2.0 / GLB / FBX / OBJ / Collada / PLY / STL
#       * meshoptimizer  (MIT)          — vertex cache, overdraw, fetch, LOD simplification, meshlets
#       * stb            (MIT / PD)     — stb_image, stb_image_resize2, stb_vorbis
#       * dr_libs        (MIT-0 / PD)   — dr_wav, dr_mp3, dr_flac
#       * bc7enc_rdo     (MIT)          — PC BC1 / BC7 hardware texture block compression
#       * astc-encoder   (Apache-2.0)   — Mobile ASTC 4x4 / 6x6 hardware texture block compression
#
# Local cache support:
#   If `${MAHO_ROOT}/.cache/deps/<name>` exists (or `-DMAHO_DEPS_CACHE_DIR=...` is set),
#   FetchContent uses `FETCHCONTENT_SOURCE_DIR_<NAME>` directly with zero network access.
include_guard(GLOBAL)
include(FetchContent)

set(MAHO_DEPS_CACHE_DIR "${MAHO_ROOT}/.cache/deps" CACHE PATH
    "Optional pre-populated local directory of third-party source checkouts")

function(_maho_bind_local_source upper_name subdir)
    if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_${upper_name}
       AND EXISTS "${MAHO_DEPS_CACHE_DIR}/${subdir}")
        set(FETCHCONTENT_SOURCE_DIR_${upper_name} "${MAHO_DEPS_CACHE_DIR}/${subdir}" CACHE PATH "" FORCE)
    endif()
endfunction()

function(_maho_configure_third_party_target target)
    set_target_properties(${target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W0)
        if(NOT MAHO_MODULAR)
            set_target_properties(${target} PROPERTIES MSVC_RUNTIME_LIBRARY MultiThreaded)
        endif()
    else()
        target_compile_options(${target} PRIVATE -w)
    endif()
endfunction()

function(maho_ensure_lz4)
    if(TARGET Maho::ThirdParty::LZ4)
        return()
    endif()

    _maho_bind_local_source(MAHO_LZ4 "lz4")
    FetchContent_Declare(
        maho_lz4
        GIT_REPOSITORY https://github.com/lz4/lz4.git
        GIT_TAG        v1.10.0
        GIT_SHALLOW    TRUE
    )
    FetchContent_GetProperties(maho_lz4)
    if(NOT maho_lz4_POPULATED)
        FetchContent_Populate(maho_lz4)
    endif()
    if(NOT EXISTS "${maho_lz4_SOURCE_DIR}/lib/lz4.h")
        message(FATAL_ERROR "Selected lz4 dependency is missing lib/lz4.h. Check MAHO_DEPS_CACHE_DIR or FETCHCONTENT_SOURCE_DIR_MAHO_LZ4.")
    endif()

    add_library(maho_lz4_static STATIC
        "${maho_lz4_SOURCE_DIR}/lib/lz4.c"
        "${maho_lz4_SOURCE_DIR}/lib/lz4hc.c"
    )
    target_include_directories(maho_lz4_static PUBLIC "${maho_lz4_SOURCE_DIR}/lib")
    _maho_configure_third_party_target(maho_lz4_static)
    add_library(Maho::ThirdParty::LZ4 ALIAS maho_lz4_static)
endfunction()

function(maho_ensure_lua54)
    if(TARGET Maho::ThirdParty::Lua54)
        return()
    endif()

    _maho_bind_local_source(MAHO_LUA54 "lua")
    FetchContent_Declare(
        maho_lua54
        GIT_REPOSITORY https://github.com/lua/lua.git
        GIT_TAG        v5.4.7
        GIT_SHALLOW    TRUE
    )
    FetchContent_GetProperties(maho_lua54)
    if(NOT maho_lua54_POPULATED)
        FetchContent_Populate(maho_lua54)
    endif()
    if(NOT EXISTS "${maho_lua54_SOURCE_DIR}/lua.h")
        message(FATAL_ERROR "Selected lua54 dependency is missing lua.h. Check MAHO_DEPS_CACHE_DIR or FETCHCONTENT_SOURCE_DIR_MAHO_LUA54.")
    endif()

    set(_lua_core_sources
        "${maho_lua54_SOURCE_DIR}/lapi.c"
        "${maho_lua54_SOURCE_DIR}/lcode.c"
        "${maho_lua54_SOURCE_DIR}/lctype.c"
        "${maho_lua54_SOURCE_DIR}/ldebug.c"
        "${maho_lua54_SOURCE_DIR}/ldo.c"
        "${maho_lua54_SOURCE_DIR}/ldump.c"
        "${maho_lua54_SOURCE_DIR}/lfunc.c"
        "${maho_lua54_SOURCE_DIR}/lgc.c"
        "${maho_lua54_SOURCE_DIR}/llex.c"
        "${maho_lua54_SOURCE_DIR}/lmem.c"
        "${maho_lua54_SOURCE_DIR}/lobject.c"
        "${maho_lua54_SOURCE_DIR}/lopcodes.c"
        "${maho_lua54_SOURCE_DIR}/lparser.c"
        "${maho_lua54_SOURCE_DIR}/lstate.c"
        "${maho_lua54_SOURCE_DIR}/lstring.c"
        "${maho_lua54_SOURCE_DIR}/ltable.c"
        "${maho_lua54_SOURCE_DIR}/ltm.c"
        "${maho_lua54_SOURCE_DIR}/lundump.c"
        "${maho_lua54_SOURCE_DIR}/lvm.c"
        "${maho_lua54_SOURCE_DIR}/lzio.c"
        "${maho_lua54_SOURCE_DIR}/lauxlib.c"
        "${maho_lua54_SOURCE_DIR}/lbaselib.c"
        "${maho_lua54_SOURCE_DIR}/lcorolib.c"
        "${maho_lua54_SOURCE_DIR}/ldblib.c"
        "${maho_lua54_SOURCE_DIR}/liolib.c"
        "${maho_lua54_SOURCE_DIR}/lmathlib.c"
        "${maho_lua54_SOURCE_DIR}/loadlib.c"
        "${maho_lua54_SOURCE_DIR}/loslib.c"
        "${maho_lua54_SOURCE_DIR}/lstrlib.c"
        "${maho_lua54_SOURCE_DIR}/ltablib.c"
        "${maho_lua54_SOURCE_DIR}/lutf8lib.c"
        "${maho_lua54_SOURCE_DIR}/linit.c"
    )

    add_library(maho_lua54_static STATIC ${_lua_core_sources})
    target_include_directories(maho_lua54_static PUBLIC "${maho_lua54_SOURCE_DIR}")
    if(MAHO_PLATFORM STREQUAL "IOS")
        # iOS forbids system()/popen(); avoid calling unavailable POSIX process APIs.
        target_compile_definitions(maho_lua54_static PRIVATE LUA_USE_IOS)
    elseif(UNIX AND NOT APPLE)
        target_compile_definitions(maho_lua54_static PRIVATE LUA_USE_POSIX)
    elseif(APPLE)
        target_compile_definitions(maho_lua54_static PRIVATE LUA_USE_MACOSX)
    endif()
    _maho_configure_third_party_target(maho_lua54_static)
    if(UNIX AND NOT APPLE)
        target_link_libraries(maho_lua54_static PRIVATE m)
    endif()
    add_library(Maho::ThirdParty::Lua54 ALIAS maho_lua54_static)
endfunction()

function(maho_ensure_miniaudio)
    if(TARGET Maho::ThirdParty::MiniAudio)
        return()
    endif()

    _maho_bind_local_source(MAHO_MINIAUDIO "miniaudio")
    FetchContent_Declare(
        maho_miniaudio
        GIT_REPOSITORY https://github.com/mackron/miniaudio.git
        GIT_TAG        0.11.21
        GIT_SHALLOW    TRUE
    )
    FetchContent_GetProperties(maho_miniaudio)
    if(NOT maho_miniaudio_POPULATED)
        FetchContent_Populate(maho_miniaudio)
    endif()
    if(NOT EXISTS "${maho_miniaudio_SOURCE_DIR}/miniaudio.h")
        message(FATAL_ERROR "Selected miniaudio dependency is missing miniaudio.h. Check MAHO_DEPS_CACHE_DIR or FETCHCONTENT_SOURCE_DIR_MAHO_MINIAUDIO.")
    endif()

    add_library(maho_miniaudio_iface INTERFACE)
    target_include_directories(maho_miniaudio_iface INTERFACE "${maho_miniaudio_SOURCE_DIR}")
    add_library(Maho::ThirdParty::MiniAudio ALIAS maho_miniaudio_iface)
endfunction()

function(maho_ensure_offline_dcc_deps)
    if(TARGET Maho::ThirdParty::OfflineDCC)
        return()
    endif()

    maho_ensure_lz4()

    # ── 1. stb (stb_image, stb_image_resize2, stb_vorbis) ────────────────────────────────────
    _maho_bind_local_source(MAHO_STB "stb")
    FetchContent_Declare(
        maho_stb
        GIT_REPOSITORY https://github.com/nothings/stb.git
        GIT_TAG        21866938dc8288aec83f31bb02e655a0d3847cd7
        GIT_SHALLOW    TRUE
    )
    FetchContent_GetProperties(maho_stb)
    if(NOT maho_stb_POPULATED)
        FetchContent_Populate(maho_stb)
    endif()
    add_library(maho_stb_iface INTERFACE)
    target_include_directories(maho_stb_iface INTERFACE
        "${maho_stb_SOURCE_DIR}"
        "${maho_stb_SOURCE_DIR}/deprecated"
    )
    add_library(Maho::ThirdParty::STB ALIAS maho_stb_iface)

    # ── 2. dr_libs (dr_wav, dr_mp3, dr_flac) ─────────────────────────────────────────────────
    _maho_bind_local_source(MAHO_DR_LIBS "dr_libs")
    FetchContent_Declare(
        maho_dr_libs
        GIT_REPOSITORY https://github.com/mackron/dr_libs.git
        GIT_TAG        dfbebc36e7a17a0f9511798c1bd77d96f0e74413
        GIT_SHALLOW    TRUE
    )
    FetchContent_GetProperties(maho_dr_libs)
    if(NOT maho_dr_libs_POPULATED)
        FetchContent_Populate(maho_dr_libs)
    endif()
    add_library(maho_dr_libs_iface INTERFACE)
    target_include_directories(maho_dr_libs_iface INTERFACE "${maho_dr_libs_SOURCE_DIR}")
    add_library(Maho::ThirdParty::DrLibs ALIAS maho_dr_libs_iface)

    # ── 3. meshoptimizer (MIT) ───────────────────────────────────────────────────────────────
    _maho_bind_local_source(MAHO_MESHOPTIMIZER "meshoptimizer")
    FetchContent_Declare(
        maho_meshoptimizer
        GIT_REPOSITORY https://github.com/zeux/meshoptimizer.git
        GIT_TAG        v0.22
        GIT_SHALLOW    TRUE
    )
    FetchContent_GetProperties(maho_meshoptimizer)
    if(NOT maho_meshoptimizer_POPULATED)
        FetchContent_Populate(maho_meshoptimizer)
    endif()
    add_library(maho_meshoptimizer_static STATIC
        "${maho_meshoptimizer_SOURCE_DIR}/src/allocator.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/clusterizer.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/indexcodec.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/indexgenerator.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/overdrawanalyzer.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/overdrawoptimizer.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/quantization.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/simplifier.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/spatialorder.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/stripifier.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/vcacheanalyzer.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/vcacheoptimizer.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/vertexcodec.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/vertexfilter.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/vfetchanalyzer.cpp"
        "${maho_meshoptimizer_SOURCE_DIR}/src/vfetchoptimizer.cpp"
    )
    target_include_directories(maho_meshoptimizer_static PUBLIC "${maho_meshoptimizer_SOURCE_DIR}/src")
    _maho_configure_third_party_target(maho_meshoptimizer_static)
    add_library(Maho::ThirdParty::MeshOptimizer ALIAS maho_meshoptimizer_static)

    # ── 4. bc7enc_rdo (MIT — PC BC1/BC7 hardware texture compression) ────────────────────────
    _maho_bind_local_source(MAHO_BC7ENC_RDO "bc7enc_rdo")
    FetchContent_Declare(
        maho_bc7enc_rdo
        GIT_REPOSITORY https://github.com/richgel999/bc7enc_rdo.git
        GIT_TAG        b9438627eef73a1157e84201b6fa6eb2ffd6d9f0
        GIT_SHALLOW    TRUE
    )
    FetchContent_GetProperties(maho_bc7enc_rdo)
    if(NOT maho_bc7enc_rdo_POPULATED)
        FetchContent_Populate(maho_bc7enc_rdo)
    endif()
    add_library(maho_bc7enc_static STATIC
        "${maho_bc7enc_rdo_SOURCE_DIR}/bc7enc.cpp"
        "${maho_bc7enc_rdo_SOURCE_DIR}/rgbcx.cpp"
    )
    target_include_directories(maho_bc7enc_static PUBLIC "${maho_bc7enc_rdo_SOURCE_DIR}")
    _maho_configure_third_party_target(maho_bc7enc_static)
    add_library(Maho::ThirdParty::BC7Enc ALIAS maho_bc7enc_static)

    # ── 5. astc-encoder (Apache-2.0 — Mobile ASTC 4x4/6x6 compression) ──────────────────────
    _maho_bind_local_source(MAHO_ASTCENC "astc-encoder")
    FetchContent_Declare(
        maho_astcenc
        GIT_REPOSITORY https://github.com/ARM-software/astc-encoder.git
        GIT_TAG        5.3.0
        GIT_SHALLOW    TRUE
    )
    FetchContent_GetProperties(maho_astcenc)
    if(NOT maho_astcenc_POPULATED)
        FetchContent_Populate(maho_astcenc)
    endif()
    add_library(maho_astcenc_static STATIC
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_averages_and_directions.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_block_sizes.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_color_quantize.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_color_unquantize.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_compress_symbolic.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_compute_variance.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_decompress_symbolic.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_diagnostic_trace.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_entry.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_find_best_partitioning.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_ideal_endpoints_and_weights.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_image.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_integer_sequence.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_mathlib.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_mathlib_softfloat.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_partition_tables.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_percentile_tables.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_pick_best_endpoint_format.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_quantization.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_symbolic_physical.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_weight_align.cpp"
        "${maho_astcenc_SOURCE_DIR}/Source/astcenc_weight_quant_xfer_tables.cpp"
    )
    target_include_directories(maho_astcenc_static PUBLIC "${maho_astcenc_SOURCE_DIR}/Source")
    target_compile_definitions(maho_astcenc_static PRIVATE
        ASTCENC_AVX=0
        ASTCENC_SSE=0
        ASTCENC_NEON=0
        ASTCENC_SVE=0
        ASTCENC_POPCNT=0
        ASTCENC_F16C=0
        ASTCENC_X86_GATHERS=0
    )
    _maho_configure_third_party_target(maho_astcenc_static)
    if(MSVC)
        target_compile_options(maho_astcenc_static PRIVATE /wd4324)
    endif()
    add_library(Maho::ThirdParty::AstcEnc ALIAS maho_astcenc_static)

    # ── 6. assimp (BSD-3-Clause — glTF 2.0 / GLB / FBX / OBJ / Collada / PLY / STL) ─────────
    _maho_bind_local_source(MAHO_ASSIMP "assimp")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_ASSIMP_TOOLS OFF CACHE BOOL "" FORCE)
    set(ASSIMP_INSTALL OFF CACHE BOOL "" FORCE)
    set(ASSIMP_NO_EXPORT ON CACHE BOOL "" FORCE)
    set(ASSIMP_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
    set(ASSIMP_INJECT_DEBUG_POSTFIX OFF CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_ZLIB ON CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_ALL_IMPORTERS_BY_DEFAULT OFF CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_ALL_EXPORTERS_BY_DEFAULT OFF CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_GLTF_IMPORTER ON CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_FBX_IMPORTER ON CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_OBJ_IMPORTER ON CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_COLLADA_IMPORTER ON CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_PLY_IMPORTER ON CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_STL_IMPORTER ON CACHE BOOL "" FORCE)
    if(MSVC AND NOT MAHO_MODULAR)
        set(USE_STATIC_CRT ON CACHE BOOL "" FORCE)
    else()
        set(USE_STATIC_CRT OFF CACHE BOOL "" FORCE)
    endif()

    FetchContent_Declare(
        maho_assimp
        GIT_REPOSITORY https://github.com/assimp/assimp.git
        GIT_TAG        v5.4.3
        GIT_SHALLOW    TRUE
    )
    FetchContent_GetProperties(maho_assimp)
    if(NOT maho_assimp_POPULATED)
        FetchContent_Populate(maho_assimp)
    endif()
    add_subdirectory("${maho_assimp_SOURCE_DIR}" "${maho_assimp_BINARY_DIR}" EXCLUDE_FROM_ALL)
    foreach(_assimp_tgt assimp zlibstatic)
        if(TARGET ${_assimp_tgt})
            _maho_configure_third_party_target(${_assimp_tgt})
        endif()
    endforeach()

    # Umbrella interface target for offline AssetCompiler
    add_library(maho_offline_dcc_deps INTERFACE)
    target_link_libraries(maho_offline_dcc_deps INTERFACE
        Maho::ThirdParty::LZ4
        Maho::ThirdParty::STB
        Maho::ThirdParty::DrLibs
        Maho::ThirdParty::MeshOptimizer
        Maho::ThirdParty::BC7Enc
        Maho::ThirdParty::AstcEnc
        assimp::assimp
    )
    add_library(Maho::ThirdParty::OfflineDCC ALIAS maho_offline_dcc_deps)
endfunction()
