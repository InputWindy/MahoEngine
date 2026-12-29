// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Private internal helpers shared across AssetCompiler translation units:
///        two-level content-addressed DDC, LZ4 chunk packing, canonical path helpers, and `.meta` JSON I/O.
#pragma once

#include <Asset/AssetFormat.h>
#include <AssetCompiler/AssetCompiler.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::AssetCompiler::Detail
{

[[nodiscard]] std::string ToLowerAscii(std::string_view S);
[[nodiscard]] std::string PathToUtf8(const std::filesystem::path& P);
[[nodiscard]] std::filesystem::path Utf8ToPath(std::string_view S);
[[nodiscard]] std::string BuildVirtualPath(std::string_view VirtualRoot,
    const std::filesystem::path& RelativeOutputPath);

[[nodiscard]] bool ReadPhysicalFile(const std::filesystem::path& Path,
    std::vector<std::byte>& OutBytes, std::string& OutError, std::size_t MaxBytes = SIZE_MAX);
[[nodiscard]] bool WritePhysicalFile(const std::filesystem::path& Path,
    std::span<const std::byte> Bytes, std::string& OutError);
[[nodiscard]] bool PackageOutputs(const std::filesystem::path& Root,
    std::span<const FCompiledAssetOutput> Outputs, const std::filesystem::path& Pak, std::string& Error);

/// @brief Two-level disk DDC (`StepA/<hex>.bin`, `StepB/<hex>.bin`) with atomic-style write.
[[nodiscard]] std::uint64_t HashCombine64(std::uint64_t Seed, std::uint64_t Value) noexcept;
[[nodiscard]] std::uint64_t HashString64(std::uint64_t Seed, std::string_view Str) noexcept;
[[nodiscard]] bool DdcLoad(const std::filesystem::path& DdcDir, std::string_view Bucket,
    std::uint64_t KeyHash, std::vector<std::byte>& OutBytes, std::size_t MaxBytes = SIZE_MAX);
void DdcStore(const std::filesystem::path& DdcDir, std::string_view Bucket,
    std::uint64_t KeyHash, std::span<const std::byte> Bytes);

/// @brief Compresses raw bytes with LZ4 (when enabled and beneficial) and populates `FAssetChunkWriteInput`.
[[nodiscard]] FAssetChunkWriteInput MakeChunkInput(EAssetChunkKind Kind,
    std::uint16_t LevelIndex,
    std::span<const std::byte> RawBytes,
    EAssetCompressionType RequestedCompression);

// ── Per-asset-class compilers ────────────────────────────────────────────────────────────────

[[nodiscard]] bool CompileTextureAsset(const std::filesystem::path& SourcePath,
    const std::vector<std::byte>& SourceBytes,
    const FAssetMetaSettings& Meta,
    const std::filesystem::path& RelativeSourcePath,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options,
    std::vector<FCompiledAssetOutput>& OutOutputs,
    std::string& OutError);

[[nodiscard]] bool CompileMeshOrRigAsset(const std::filesystem::path& SourcePath,
    const std::vector<std::byte>& SourceBytes,
    const FAssetMetaSettings& Meta,
    const std::filesystem::path& RelativeSourcePath,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options,
    std::vector<FCompiledAssetOutput>& OutOutputs,
    std::string& OutError);

[[nodiscard]] bool CompileAudioAsset(const std::filesystem::path& SourcePath,
    const std::vector<std::byte>& SourceBytes,
    const FAssetMetaSettings& Meta,
    const std::filesystem::path& RelativeSourcePath,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options,
    std::vector<FCompiledAssetOutput>& OutOutputs,
    std::string& OutError);

[[nodiscard]] bool LoadMaterialTextureMeta(const std::filesystem::path& Path, std::string_view VirtualPath,
    FAssetMetaSettings& Meta, std::string& Error);
[[nodiscard]] bool PrepareMaterialX(const std::filesystem::path& SourcePath,
    const std::filesystem::path& SourceRoot, std::span<const std::byte> Xml,
    const FCompileOptions& Options, FAssetMetaSettings& Meta, std::vector<std::byte>& Payload, std::string& Error);

[[nodiscard]] bool CompileDataAsset(const std::filesystem::path& SourcePath,
    const std::vector<std::byte>& SourceBytes,
    const FAssetMetaSettings& Meta,
    const std::filesystem::path& RelativeSourcePath,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options,
    std::vector<FCompiledAssetOutput>& OutOutputs,
    std::string& OutError,
    std::span<const std::byte> CookedSurface = {});

} // namespace Maho::AssetCompiler::Detail
