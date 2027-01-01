// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Single-pass generic DataAsset compiler (`.json`, `.marc`, `.mmat`, `.mcell`, `.mdata`):
///        Validates header/magic, infers type & encoding (`Json` / `MarcV1` / `Raw`), extracts
///        optional `"$type"` tag from UTF-8 JSON payloads, and packs into `.masset` v1 with DDC.
#include "CompilerInternal.h"
#include <Asset/SceneAssetCodec.h>
#include <Material/SurfaceAssetCodec.h>

#include <chrono>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::AssetCompiler::Detail
{

namespace
{

[[nodiscard]] bool IsMarcV1Payload(std::span<const std::byte> Bytes) noexcept
{
    return Bytes.size() >= 4u
        && Bytes[0] == std::byte{ 'M' }
        && Bytes[1] == std::byte{ 'A' }
        && Bytes[2] == std::byte{ 'R' }
        && Bytes[3] == std::byte{ 'C' };
}

[[nodiscard]] std::string TryExtractJsonDollarType(std::span<const std::byte> Bytes)
{
    const std::string_view Text(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
    std::size_t Pos = Text.find("\"$type\"");
    if (Pos == std::string_view::npos) { return {}; }
    Pos = Text.find(':', Pos + 7u);
    if (Pos == std::string_view::npos) { return {}; }
    Pos = Text.find('"', Pos + 1u);
    if (Pos == std::string_view::npos) { return {}; }
    const std::size_t End = Text.find('"', Pos + 1u);
    if (End == std::string_view::npos) { return {}; }
    return std::string(Text.substr(Pos + 1u, End - (Pos + 1u)));
}

// Scene and surface cache entries carry a checksum bound to this request.
// A truncated entry or an entry copied from another key is a cache miss.
[[nodiscard]] bool CheckCacheStamp(std::uint64_t Key, std::vector<std::byte>& Image)
{
    if (Image.size() <= 8) { return false; }
    FAssetBinaryReader Trailer(std::span<const std::byte>(Image).last(8));
    std::uint64_t Stamp{};
    if (!Trailer.ReadU64(Stamp)) { return false; }
    Image.resize(Image.size() - 8);
    return Stamp == HashCombine64(Key, ComputeAssetHash64(Image.data(), Image.size()));
}

bool MatchesSurface(std::span<const std::byte> Image, std::string_view Path, const FAssetMetaSettings& Meta,
    std::uint64_t SourceHash, std::uint64_t PayloadHash, std::size_t PayloadBytes)
{
    FAssetHeader Header;
    return ParseAssetHeader(Image, Header, Image.size()) && Header.AssetType == EAssetType::Material
        && Header.SchemaVersion == KSurfaceAssetSchemaVersion && Header.TypeTag == SurfaceAssetDetail::TypeTag
        && Header.TargetPlatform == EAssetTargetPlatform::Neutral && Header.Guid == Meta.Guid
        && Header.SourceHash64 == SourceHash && Header.VirtualPath == Path && Header.Dependencies == Meta.ExtraDependencies
        && Header.Chunks.size() == 2 && Header.Chunks.front().Kind == EAssetChunkKind::Metadata
        && Header.Chunks.back().Kind == EAssetChunkKind::DataBlob
        && Header.Chunks.back().ContentHash64 == PayloadHash && Header.Chunks.back().UncompressedSize == PayloadBytes;
}

// Stage on the same filesystem. A failed write, close or rename leaves the
// last successful material intact. Never reuse someone else's staging file.
bool PublishSurface(const std::filesystem::path& Path, std::span<const std::byte> Bytes, std::string& Error)
{
    namespace Fs = std::filesystem;
    const auto Stage = Path.parent_path() / (".surface-"
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto File = Stage / "output";
    std::error_code Ec;
    if (!Fs::create_directories(Stage, Ec))
    {
        Error = "could not stage cooked surface";
        return false;
    }
    bool Written = WritePhysicalFile(File, Bytes, Error);
    if (Written)
    {
        Fs::rename(File, Path, Ec);
        if (Ec) { Error = "could not publish cooked surface: " + Ec.message(); Written = false; }
    }
    if (!Written) { Fs::remove(File, Ec); }
    Fs::remove(Stage, Ec);
    return Written;
}
} // namespace

bool CompileDataAsset(const std::filesystem::path& SourcePath,
    const std::vector<std::byte>& SourceBytes,
    const FAssetMetaSettings& Meta,
    const std::filesystem::path& RelativeSourcePath,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options,
    std::vector<FCompiledAssetOutput>& OutOutputs,
    std::string& OutError,
    std::span<const std::byte> CookedSurface)
{
    std::filesystem::path RelOut = RelativeSourcePath;
    RelOut.replace_extension(".masset");
    const std::filesystem::path AbsOut = OutputRoot / RelOut;
    const std::string VirtualPath = BuildVirtualPath(Options.VirtualRoot, RelOut);
    const std::uint64_t SourceHash = ComputeAssetHash64(SourceBytes.data(), SourceBytes.size());

    const std::string Ext = ToLowerAscii(PathToUtf8(SourcePath.extension()));
    const bool IsSurface = Ext == ".mtlx";
    const auto Payload = IsSurface ? CookedSurface : std::span<const std::byte>(SourceBytes);
    EAssetType AssetType = EAssetType::DataAsset;
    if (Ext == ".mmat")      { AssetType = EAssetType::Material; }
    else if (Ext == ".mcell") { AssetType = EAssetType::WorldCell; }
    if (Meta.ExplicitType != EAssetType::Unknown) { AssetType = Meta.ExplicitType; }

    EAssetDataEncoding Encoding = EAssetDataEncoding::Raw;
    const bool IsScene = Ext == ".mcell" && Meta.ExplicitType == EAssetType::WorldCell;
    const bool RawBlob = Options.bRawDataBlob && Ext == ".mdata";
    if (!RawBlob && !IsSurface && (IsMarcV1Payload(SourceBytes) || Ext == ".marc"))
    {
        Encoding = EAssetDataEncoding::MarcV1;
    }
    else if (Ext == ".json" || Ext == ".mmat" || (Ext == ".mcell" && !IsScene))
    {
        Encoding = EAssetDataEncoding::Json;
    }

    std::string TypeName = Meta.ReflectedTypeName;
    if (TypeName.empty() && Encoding == EAssetDataEncoding::Json)
    {
        TypeName = TryExtractJsonDollarType(SourceBytes);
    }
    if (!IsScene && AssetType == EAssetType::WorldCell && TypeName == SceneAssetCodecDetail::TypeTag)
    {
        OutError = "Maho.SceneAsset requires an MCEL scene";
        return false;
    }
    if (IsSurface != (TypeName == SurfaceAssetDetail::TypeTag)
        || (IsSurface && (AssetType != EAssetType::Material || Payload.empty())))
    {
        OutError = "Maho.SurfaceDocument requires a compiled MaterialX source";
        return false;
    }

    std::uint64_t KeyB = HashCombine64(KAssetCompilerVersion, SourceHash);
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(AssetType));
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(Encoding));
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(Meta.Compression));
    KeyB = HashCombine64(KeyB, Meta.Guid.High);
    KeyB = HashCombine64(KeyB, Meta.Guid.Low);
    KeyB = HashString64(KeyB, VirtualPath);
    KeyB = HashString64(KeyB, TypeName);
    if (IsScene) { KeyB = HashCombine64(KeyB, KSceneAssetSchemaVersion); }
    const auto PayloadHash = IsSurface ? ComputeAssetHash64(Payload.data(), Payload.size()) : 0;
    if (IsSurface)
    {
        // Revalidate the XML and each texture sidecar before consulting DDC.
        // The derived payload captures translator output and per-slot GUIDs.
        KeyB = HashCombine64(HashCombine64(KeyB, KSurfaceAssetSchemaVersion), PayloadHash);
    }

    std::vector<std::byte> FinalImage;
    const bool IsCell = AssetType == EAssetType::WorldCell;
    const auto* Bucket = IsSurface ? "SurfaceStepB" : IsCell ? "SceneStepB" : "DataStepB";
    const auto Publish = [&] {
        return IsSurface ? PublishSurface(AbsOut, FinalImage, OutError) : WritePhysicalFile(AbsOut, FinalImage, OutError);
    };
    // A raw bake already knows its payload length. Limit the cache read
    // before allocation as well as validating the resulting package later.
    const auto MaxImage = IsSurface ? SurfaceAssetDetail::MaxBytes + 65536u
        : RawBlob && Payload.size() <= SIZE_MAX - 65536u ? Payload.size() + 65536u : SIZE_MAX;
    if (DdcLoad(Options.DdcDirectory, Bucket, KeyB, FinalImage, MaxImage)
        && (!(IsCell || IsSurface) || CheckCacheStamp(KeyB, FinalImage))
        && (!IsSurface || MatchesSurface(FinalImage, VirtualPath, Meta, SourceHash, PayloadHash, Payload.size())))
    {
        if (!Publish()) { return false; }
        FCompiledAssetOutput Out{};
        Out.Guid           = Meta.Guid;
        Out.AssetType      = AssetType;
        Out.VirtualPath    = VirtualPath;
        Out.OutputFilePath = AbsOut;
        Out.OutputBytes    = FinalImage.size();
        Out.bDdcStepAHit   = !IsScene && !IsSurface;
        Out.bDdcStepBHit   = true;
        OutOutputs.push_back(std::move(Out));
        return true;
    }

    FDataAssetMeta DataMeta{};
    DataMeta.Encoding          = Encoding;
    DataMeta.PayloadBytes      = static_cast<std::uint32_t>(Payload.size());
    DataMeta.ReflectedTypeName = TypeName;

    std::vector<std::byte> MetaBytes;
    SerializeDataAssetMeta(DataMeta, MetaBytes);

    std::vector<FAssetChunkWriteInput> Chunks;
    Chunks.push_back(MakeChunkInput(EAssetChunkKind::Metadata, 0u, MetaBytes, Meta.Compression));
    Chunks.push_back(MakeChunkInput(EAssetChunkKind::DataBlob, 0u, Payload, Meta.Compression));

    FAssetHeader Header{};
    Header.AssetType      = AssetType;
    Header.TargetPlatform = EAssetTargetPlatform::Neutral;
    Header.SchemaVersion  = IsSurface ? KSurfaceAssetSchemaVersion : IsScene ? KSceneAssetSchemaVersion : 1u;
    Header.Guid           = Meta.Guid;
    Header.SourceHash64   = SourceHash;
    Header.VirtualPath    = VirtualPath;
    Header.TypeTag        = TypeName.empty() ? ToString(AssetType) : TypeName;
    Header.Dependencies   = Meta.ExtraDependencies;

    if (!BuildAssetFileImage(Header, Chunks, FinalImage))
    {
        OutError = "BuildAssetFileImage failed for DataAsset";
        return false;
    }

    if ((IsCell || IsSurface) && !Options.DdcDirectory.empty())
    {
        const auto Size = FinalImage.size();
        const auto Stamp = HashCombine64(KeyB, ComputeAssetHash64(FinalImage.data(), Size));
        FAssetBinaryWriter(FinalImage).WriteU64(Stamp);
        DdcStore(Options.DdcDirectory, Bucket, KeyB, FinalImage);
        FinalImage.resize(Size);
    }
    else { DdcStore(Options.DdcDirectory, Bucket, KeyB, FinalImage); }
    if (!Publish()) { return false; }

    FCompiledAssetOutput Out{};
    Out.Guid           = Meta.Guid;
    Out.AssetType      = AssetType;
    Out.VirtualPath    = VirtualPath;
    Out.OutputFilePath = AbsOut;
    Out.OutputBytes    = FinalImage.size();
    OutOutputs.push_back(std::move(Out));
    return true;
}

} // namespace Maho::AssetCompiler::Detail
