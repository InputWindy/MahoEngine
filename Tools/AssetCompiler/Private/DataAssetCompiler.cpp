// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Single-pass generic DataAsset compiler (`.json`, `.marc`, `.mmat`, `.mcell`, `.mdata`):
///        Validates header/magic, infers type & encoding (`Json` / `MarcV1` / `Raw`), extracts
///        optional `"$type"` tag from UTF-8 JSON payloads, and packs into `.masset` v1 with DDC.
#include "CompilerInternal.h"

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
    if (IsMarcV1Payload(SourceBytes) || Ext == ".marc")
    {
        Encoding = EAssetDataEncoding::MarcV1;
    }
    else if (Ext == ".json" || Ext == ".mmat" || Ext == ".mcell")
    {
        Encoding = EAssetDataEncoding::Json;
    }

    std::string TypeName = Meta.ReflectedTypeName;
    if (TypeName.empty() && Encoding == EAssetDataEncoding::Json)
    {
        TypeName = TryExtractJsonDollarType(SourceBytes);
    }

    std::uint64_t KeyB = HashCombine64(KAssetCompilerVersion, SourceHash);
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(AssetType));
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(Encoding));
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(Meta.Compression));
    KeyB = HashCombine64(KeyB, Meta.Guid.High);
    KeyB = HashCombine64(KeyB, Meta.Guid.Low);
    KeyB = HashString64(KeyB, VirtualPath);
    KeyB = HashString64(KeyB, TypeName);

    std::vector<std::byte> FinalImage;
    if (DdcLoad(Options.DdcDirectory, "DataStepB", KeyB, FinalImage))
    {
        if (!WritePhysicalFile(AbsOut, FinalImage, OutError)) { return false; }
        FCompiledAssetOutput Out{};
        Out.Guid           = Meta.Guid;
        Out.AssetType      = AssetType;
        Out.VirtualPath    = VirtualPath;
        Out.OutputFilePath = AbsOut;
        Out.OutputBytes    = FinalImage.size();
        Out.bDdcStepAHit   = true;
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
    Header.SchemaVersion  = 1u;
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

    DdcStore(Options.DdcDirectory, "DataStepB", KeyB, FinalImage);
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
