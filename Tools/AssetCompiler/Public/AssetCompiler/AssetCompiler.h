// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Public C++ API of the single-pass offline DCC -> `.masset` / `.mpak` Asset Compiler.
///
/// Architectural Design:
///   - Single-pass compilation: `<DCC source> + optional sidecar <.meta JSON> -> <target platform .masset>`.
///   - Internal two-level content-addressed DDC (`Step A` platform-neutral intermediate +
///     `Step B` target-platform cooked `.masset`) so platform switches or meta-only tweaks
///     never waste time re-parsing heavy DCC files.
///   - All third-party DCC libraries (assimp, meshoptimizer, stb, dr_libs, bc7enc_rdo, astc-encoder)
///     are strictly hidden inside `Tools/AssetCompiler` private translation units.
#pragma once

#include <Asset/AssetTypes.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace Maho::AssetCompiler
{

inline constexpr std::uint32_t KAssetCompilerVersion = 1u;

/// @brief Sidecar `.meta` import/cook settings (persisted as lightweight UTF-8 JSON alongside DCC files).
struct FAssetMetaSettings
{
    FAssetGuid Guid{};
    EAssetType ExplicitType = EAssetType::Unknown; ///< Auto-detected from file extension when Unknown

    // Texture options
    bool                bSRGB              = true;
    bool                bIsNormalMap       = false;
    bool                bGenerateMipmaps   = true;
    std::uint32_t       MaxTextureSize     = 0; ///< 0 = keep source dimensions
    EAssetTextureFormat OverrideFormat     = EAssetTextureFormat::Unknown; ///< Unknown = choose by target platform

    // Mesh / Skeletal options
    float               ScaleFactor        = 1.0f;
    bool                bGenerateLods      = true;
    std::uint32_t       LodCount           = 3; ///< Up to 4 LOD levels (LOD0..LOD3)
    bool                bGenerateMeshlets  = true;
    bool                bFlipUVs           = false;
    std::vector<FAssetGuid> DefaultMaterials; ///< Imported slot order. Empty GUID or omitted tail = no default.

    // Audio options
    std::uint32_t       AudioPageFrames    = 4096; ///< PCM frames per streaming AudioPcm chunk
    bool                bForceMono         = false;

    // DataAsset options
    std::string         ReflectedTypeName;

    // Common options
    EAssetCompressionType Compression      = EAssetCompressionType::LZ4;
    std::vector<FAssetGuid> ExtraDependencies;
};

struct FMaterialXVariant;
struct FCompileOptions
{
    EAssetTargetPlatform  TargetPlatform = EAssetTargetPlatform::Windows;
    std::filesystem::path DdcDirectory; ///< Empty = disable disk DDC
    bool                  bWriteSidecarMeta = true;
    bool                  bEnableCompression = true;
    std::string           VirtualRoot = "/Content";
    // An explicit raw .mdata payload may start with archive magic. Ignore
    // magic for this extension only. Legacy auto-detection remains the default.
    bool                  bRawDataBlob = false;
    // Optional, borrowed for this synchronous compilation. Only .mtlx uses it.
    const FMaterialXVariant* MaterialXVariant{};
};

struct FCompiledAssetOutput
{
    FAssetGuid            Guid{};
    EAssetType            AssetType = EAssetType::Unknown;
    std::string           VirtualPath;
    std::filesystem::path OutputFilePath;
    std::uint64_t         OutputBytes = 0;
    bool                  bDdcStepAHit = false;
    bool                  bDdcStepBHit = false;
};

struct FCompileResult
{
    bool                              bSucceeded = false;
    std::vector<FCompiledAssetOutput> Outputs; ///< Primary asset + companion assets (e.g. Skeleton, AnimationClips)
    std::string                       Error;
};

struct FDirectoryCompileSummary
{
    bool                              bSucceeded = false;
    std::size_t                       SourceFilesProcessed = 0;
    std::size_t                       AssetsProduced       = 0;
    std::size_t                       DdcStepAHits         = 0;
    std::size_t                       DdcStepBHits         = 0;
    std::size_t                       Failures             = 0;
    std::vector<FCompiledAssetOutput> Outputs;
    std::vector<std::string>          Errors;
};

/// @brief Infers `EAssetType` from a source filename extension.
[[nodiscard]] EAssetType DetectAssetTypeFromExtension(const std::filesystem::path& SourcePath);

/// @brief Loads `<SourcePath>.meta` if present, or synthesizes deterministic defaults (and writes
///        the sidecar `.meta` if `bWriteIfMissing == true`).
///        For MCEL cells the source owns the GUID. A conflicting sidecar fails the import.
[[nodiscard]] bool LoadOrCreateMeta(const std::filesystem::path& SourcePath,
    std::string_view CanonicalVirtualBase,
    FAssetMetaSettings& OutMeta,
    bool bWriteIfMissing,
    std::string& OutError);

/// @brief Compiles one source DCC / Data file into one or more target-platform `.masset` files.
///        Note: A rigged DCC scene (e.g. `.gltf`/`.glb`/`.fbx`) automatically emits:
///          - `<Stem>.masset` (`StaticMesh` or `SkeletalMesh`)
///          - `<Stem>.skeleton.masset` (`Skeleton`, when bones exist)
///          - `<Stem>.anim_<N>.masset` (`AnimationClip`, for each animation track in the scene)
[[nodiscard]] FCompileResult CompileSingleFile(const std::filesystem::path& SourcePath,
    const std::filesystem::path& SourceRoot,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options);

/// @brief Recursively compiles an entire source content directory into `OutputRoot`,
///        optionally packing all produced `.masset` files into a `.mpak` archive.
///        The archive contains only this invocation's manifest. For a loose mount, use
///        a dedicated clean directory. On failure some files may already have been written.
[[nodiscard]] FDirectoryCompileSummary CompileDirectory(const std::filesystem::path& SourceRoot,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options,
    const std::filesystem::path& OptionalPakOutputPath = {});

/// @brief Packages a directory of `.masset` files into a VFS-compatible `.mpak` v1 archive.
[[nodiscard]] bool PackageDirectoryToPak(const std::filesystem::path& CookedRoot,
    const std::filesystem::path& PakOutputPath,
    std::string& OutError);

} // namespace Maho::AssetCompiler
