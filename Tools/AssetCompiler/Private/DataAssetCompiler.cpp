// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Single-pass generic DataAsset compiler (`.json`, `.marc`, `.mmat`, `.mcell`, `.mdata`):
///        Validates header/magic, infers type & encoding (`Json` / `MarcV1` / `Raw`), extracts
///        optional `"$type"` tag from UTF-8 JSON payloads, and packs into `.masset` v1 with DDC.
#include "CompilerInternal.h"
#include <Asset/SceneAssetCodec.h>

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

// Scene cache entries carry a checksum bound to this particular request.
// A truncated entry or an entry copied from another key is a cache miss.
[[nodiscard]] bool CheckSceneCache(std::uint64_t Key, std::vector<std::byte>& Image)
{
    if (Image.size() <= 8) { return false; }
    FAssetBinaryReader Trailer(std::span<const std::byte>(Image).last(8));
    std::uint64_t Stamp{};
    if (!Trailer.ReadU64(Stamp)) { return false; }
    Image.resize(Image.size() - 8);
    return Stamp == HashCombine64(Key, ComputeAssetHash64(Image.data(), Image.size()));
}
} // namespace

bool CompileDataAsset(const std::filesystem::path& SourcePath,
    const std::vector<std::byte>& SourceBytes,
    const FAssetMetaSettings& Meta,
    const std::filesystem::path& RelativeSourcePath,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options,
    std::vector<FCompiledAssetOutput>& OutOutputs,
    std::string& OutError)
{
    std::filesystem::path RelOut = RelativeSourcePath;
    RelOut.replace_extension(".masset");
    const std::filesystem::path AbsOut = OutputRoot / RelOut;
    const std::string VirtualPath = BuildVirtualPath(Options.VirtualRoot, RelOut);
    const std::uint64_t SourceHash = ComputeAssetHash64(SourceBytes.data(), SourceBytes.size());

    const std::string Ext = ToLowerAscii(PathToUtf8(SourcePath.extension()));
    EAssetType AssetType = EAssetType::DataAsset;
    if (Ext == ".mmat")      { AssetType = EAssetType::Material; }
    else if (Ext == ".mcell") { AssetType = EAssetType::WorldCell; }
    if (Meta.ExplicitType != EAssetType::Unknown) { AssetType = Meta.ExplicitType; }

    EAssetDataEncoding Encoding = EAssetDataEncoding::Raw;
    const bool IsScene = Ext == ".mcell" && Meta.ExplicitType == EAssetType::WorldCell;
    if (IsMarcV1Payload(SourceBytes) || Ext == ".marc")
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

    std::uint64_t KeyB = HashCombine64(KAssetCompilerVersion, SourceHash);
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(AssetType));
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(Encoding));
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(Meta.Compression));
    KeyB = HashCombine64(KeyB, Meta.Guid.High);
    KeyB = HashCombine64(KeyB, Meta.Guid.Low);
    KeyB = HashString64(KeyB, VirtualPath);
    KeyB = HashString64(KeyB, TypeName);
    if (IsScene) { KeyB = HashCombine64(KeyB, KSceneAssetSchemaVersion); }

    std::vector<std::byte> FinalImage;
    const bool IsCell = AssetType == EAssetType::WorldCell;
    const auto* Bucket = IsCell ? "SceneStepB" : "DataStepB";
    if (DdcLoad(Options.DdcDirectory, Bucket, KeyB, FinalImage)
        && (!IsCell || CheckSceneCache(KeyB, FinalImage)))
    {
        if (!WritePhysicalFile(AbsOut, FinalImage, OutError)) { return false; }
        FCompiledAssetOutput Out{};
        Out.Guid           = Meta.Guid;
        Out.AssetType      = AssetType;
        Out.VirtualPath    = VirtualPath;
        Out.OutputFilePath = AbsOut;
        Out.OutputBytes    = FinalImage.size();
        Out.bDdcStepAHit   = !IsScene; // The source definition was always validated.
        Out.bDdcStepBHit   = true;
        OutOutputs.push_back(std::move(Out));
        return true;
    }

    FDataAssetMeta DataMeta{};
    DataMeta.Encoding          = Encoding;
    DataMeta.PayloadBytes      = static_cast<std::uint32_t>(SourceBytes.size());
    DataMeta.ReflectedTypeName = TypeName;

    std::vector<std::byte> MetaBytes;
    SerializeDataAssetMeta(DataMeta, MetaBytes);

    std::vector<FAssetChunkWriteInput> Chunks;
    Chunks.push_back(MakeChunkInput(EAssetChunkKind::Metadata, 0u, MetaBytes, Meta.Compression));
    Chunks.push_back(MakeChunkInput(EAssetChunkKind::DataBlob, 0u, SourceBytes, Meta.Compression));

    FAssetHeader Header{};
    Header.AssetType      = AssetType;
    Header.TargetPlatform = EAssetTargetPlatform::Neutral;
    Header.SchemaVersion  = IsScene ? KSceneAssetSchemaVersion : 1u;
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

    if (IsCell && !Options.DdcDirectory.empty())
    {
        const auto Size = FinalImage.size();
        const auto Stamp = HashCombine64(KeyB, ComputeAssetHash64(FinalImage.data(), Size));
        FAssetBinaryWriter(FinalImage).WriteU64(Stamp);
        DdcStore(Options.DdcDirectory, Bucket, KeyB, FinalImage);
        FinalImage.resize(Size);
    }
    else { DdcStore(Options.DdcDirectory, Bucket, KeyB, FinalImage); }
    if (!WritePhysicalFile(AbsOut, FinalImage, OutError)) { return false; }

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
