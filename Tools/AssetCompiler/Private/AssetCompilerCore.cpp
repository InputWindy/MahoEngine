// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Core single-pass AssetCompiler driver: `.meta` JSON read/write, two-level DDC,
///        LZ4 chunk encoding, directory traversal, and VFS `.mpak` v1 packaging.
#include "CompilerInternal.h"

#include <lz4.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <system_error>
#include <utility>

namespace Maho::AssetCompiler::Detail
{

std::string ToLowerAscii(std::string_view S)
{
    std::string Out;
    Out.reserve(S.size());
    for (const char C : S)
    {
        if (C >= 'A' && C <= 'Z') { Out.push_back(static_cast<char>(C - 'A' + 'a')); }
        else { Out.push_back(C); }
    }
    return Out;
}

std::string PathToUtf8(const std::filesystem::path& P)
{
    const auto U8 = P.generic_u8string();
    return std::string(reinterpret_cast<const char*>(U8.data()), U8.size());
}

std::filesystem::path Utf8ToPath(std::string_view S)
{
    return std::filesystem::path(std::u8string(S.begin(), S.end()));
}

std::string BuildVirtualPath(std::string_view VirtualRoot,
    const std::filesystem::path& RelativeOutputPath)
{
    std::string Root(VirtualRoot);
    if (Root.empty()) { Root = "/Content"; }
    if (Root.front() != '/') { Root.insert(Root.begin(), '/'); }
    while (Root.size() > 1u && Root.back() == '/') { Root.pop_back(); }

    std::string Rel = PathToUtf8(RelativeOutputPath);
    while (!Rel.empty() && Rel.front() == '/') { Rel.erase(Rel.begin()); }
    if (Root == "/") { return "/" + Rel; }
    return Root + "/" + Rel;
}

bool ReadPhysicalFile(const std::filesystem::path& Path,
    std::vector<std::byte>& OutBytes, std::string& OutError)
{
    OutBytes.clear();
    std::ifstream F(Path, std::ios::binary | std::ios::ate);
    if (!F.is_open())
    {
        OutError = "failed to open source file: " + PathToUtf8(Path);
        return false;
    }
    const std::streamoff Size = F.tellg();
    if (Size < 0)
    {
        OutError = "failed to query file size: " + PathToUtf8(Path);
        return false;
    }
    OutBytes.resize(static_cast<std::size_t>(Size));
    if (Size > 0)
    {
        F.seekg(0, std::ios::beg);
        if (!F.read(reinterpret_cast<char*>(OutBytes.data()), Size))
        {
            OutBytes.clear();
            OutError = "failed to read source file: " + PathToUtf8(Path);
            return false;
        }
    }
    return true;
}

bool WritePhysicalFile(const std::filesystem::path& Path,
    std::span<const std::byte> Bytes, std::string& OutError)
{
    std::error_code Ec;
    if (Path.has_parent_path())
    {
        std::filesystem::create_directories(Path.parent_path(), Ec);
        if (Ec)
        {
            OutError = "failed to create output directory: " + PathToUtf8(Path.parent_path());
            return false;
        }
    }
    std::ofstream F(Path, std::ios::binary | std::ios::trunc);
    if (!F.is_open())
    {
        OutError = "failed to open output file for write: " + PathToUtf8(Path);
        return false;
    }
    if (!Bytes.empty())
    {
        F.write(reinterpret_cast<const char*>(Bytes.data()),
            static_cast<std::streamsize>(Bytes.size()));
        if (!F.good())
        {
            OutError = "failed while writing output file: " + PathToUtf8(Path);
            return false;
        }
    }
    return true;
}

std::uint64_t HashCombine64(std::uint64_t Seed, std::uint64_t Value) noexcept
{
    Seed ^= Value + 0x9E3779B97F4A7C15ull + (Seed << 6u) + (Seed >> 2u);
    Seed ^= Seed >> 30u;
    Seed *= 0xBF58476D1CE4E5B9ull;
    Seed ^= Seed >> 27u;
    Seed *= 0x94D049BB133111EBull;
    Seed ^= Seed >> 31u;
    return Seed;
}

std::uint64_t HashString64(std::uint64_t Seed, std::string_view Str) noexcept
{
    return HashCombine64(Seed, ComputeAssetHash64(Str.data(), Str.size()));
}

namespace
{
[[nodiscard]] std::string Hex64(std::uint64_t V)
{
    char Buf[17]{};
    std::snprintf(Buf, sizeof(Buf), "%016llx", static_cast<unsigned long long>(V));
    return std::string(Buf);
}
} // namespace

bool DdcLoad(const std::filesystem::path& DdcDir, std::string_view Bucket,
    std::uint64_t KeyHash, std::vector<std::byte>& OutBytes)
{
    if (DdcDir.empty()) { return false; }
    const std::filesystem::path File = DdcDir / Bucket / (Hex64(KeyHash) + ".ddc");
    std::error_code Ec;
    if (!std::filesystem::is_regular_file(File, Ec) || Ec) { return false; }
    std::string Ignored;
    return ReadPhysicalFile(File, OutBytes, Ignored);
}

void DdcStore(const std::filesystem::path& DdcDir, std::string_view Bucket,
    std::uint64_t KeyHash, std::span<const std::byte> Bytes)
{
    if (DdcDir.empty()) { return; }
    const std::filesystem::path File = DdcDir / Bucket / (Hex64(KeyHash) + ".ddc");
    std::string Ignored;
    (void)WritePhysicalFile(File, Bytes, Ignored);
}

FAssetChunkWriteInput MakeChunkInput(EAssetChunkKind Kind,
    std::uint16_t LevelIndex,
    std::span<const std::byte> RawBytes,
    EAssetCompressionType RequestedCompression)
{
    FAssetChunkWriteInput Out{};
    Out.Kind             = Kind;
    Out.LevelIndex       = LevelIndex;
    Out.UncompressedSize = static_cast<std::uint64_t>(RawBytes.size());
    Out.ContentHash64    = ComputeAssetHash64(RawBytes.data(), RawBytes.size());
    Out.Compression      = EAssetCompressionType::None;

    if (!RawBytes.empty()
        && RequestedCompression == EAssetCompressionType::LZ4
        && RawBytes.size() <= static_cast<std::size_t>(LZ4_MAX_INPUT_SIZE))
    {
        const int SrcSize = static_cast<int>(RawBytes.size());
        const int MaxDst  = LZ4_compressBound(SrcSize);
        if (MaxDst > 0)
        {
            std::vector<std::byte> Tmp(static_cast<std::size_t>(MaxDst));
            const int Written = LZ4_compress_default(
                reinterpret_cast<const char*>(RawBytes.data()),
                reinterpret_cast<char*>(Tmp.data()),
                SrcSize,
                MaxDst);
            if (Written > 0 && static_cast<std::size_t>(Written) < RawBytes.size())
            {
                Tmp.resize(static_cast<std::size_t>(Written));
                Out.StoredBytes = std::move(Tmp);
                Out.Compression = EAssetCompressionType::LZ4;
                return Out;
            }
        }
    }

    Out.StoredBytes.assign(RawBytes.begin(), RawBytes.end());
    return Out;
}

} // namespace Maho::AssetCompiler::Detail

namespace Maho::AssetCompiler
{

namespace
{

// Minimal deterministic flat JSON reader/writer for lightweight `.meta` sidecar files.
[[nodiscard]] bool ExtractJsonStringField(std::string_view Text, std::string_view Key, std::string& Out)
{
    const std::string Pattern = "\"" + std::string(Key) + "\"";
    std::size_t Pos = Text.find(Pattern);
    if (Pos == std::string_view::npos) { return false; }
    Pos = Text.find(':', Pos + Pattern.size());
    if (Pos == std::string_view::npos) { return false; }
    Pos = Text.find('"', Pos + 1u);
    if (Pos == std::string_view::npos) { return false; }
    const std::size_t End = Text.find('"', Pos + 1u);
    if (End == std::string_view::npos) { return false; }
    Out.assign(Text.substr(Pos + 1u, End - (Pos + 1u)));
    return true;
}

// A positional list keeps duplicate source material names unambiguous.
// Null leaves a slot unbound. Invalid entries must never shift later slots.
[[nodiscard]] bool ReadDefaultMaterials(std::string_view Text, FAssetMetaSettings& Meta)
{
    constexpr std::string_view Field = "\"defaultMaterials\"";
    const auto Start = Text.find(Field);
    if (Start == std::string_view::npos) { return true; }
    Text.remove_prefix(Start + Field.size());
    if (Text.find(Field) != std::string_view::npos) { return false; }
    auto Take = [&](char Token)
    {
        while (!Text.empty() && std::isspace(static_cast<unsigned char>(Text.front()))) { Text.remove_prefix(1); }
        if (Text.empty() || Text.front() != Token) { return false; }
        Text.remove_prefix(1);
        return true;
    };
    if (!Take(':') || !Take('[')) { return false; }
    std::vector<FAssetGuid> Values;
    if (!Take(']'))
    {
        for (;;)
        {
            if (Values.size() >= KMaxMeshMaterialSlots) { return false; }
            FAssetGuid Id{};
            if (Take('"'))
            {
                const auto End = Text.find('"');
                if (End == std::string_view::npos || !FAssetGuid::Parse(Text.substr(0, End), Id)
                    || !Id.IsValid() || Id == Meta.Guid) { return false; }
                Text.remove_prefix(End + 1u);
            }
            else if (Text.starts_with("null")) { Text.remove_prefix(4); }
            else { return false; }
            Values.push_back(Id);
            if (Take(']')) { break; }
            if (!Take(',')) { return false; }
        }
    }
    if (!Take(',') && !Take('}')) { return false; }
    Meta.DefaultMaterials = std::move(Values);
    return true;
}

[[nodiscard]] bool ExtractJsonBoolField(std::string_view Text, std::string_view Key, bool& Out)
{
    const std::string Pattern = "\"" + std::string(Key) + "\"";
    std::size_t Pos = Text.find(Pattern);
    if (Pos == std::string_view::npos) { return false; }
    Pos = Text.find(':', Pos + Pattern.size());
    if (Pos == std::string_view::npos) { return false; }
    ++Pos;
    while (Pos < Text.size() && std::isspace(static_cast<unsigned char>(Text[Pos]))) { ++Pos; }
    if (Text.substr(Pos, 4u) == "true")  { Out = true;  return true; }
    if (Text.substr(Pos, 5u) == "false") { Out = false; return true; }
    return false;
}

[[nodiscard]] bool ExtractJsonDoubleField(std::string_view Text, std::string_view Key, double& Out)
{
    const std::string Pattern = "\"" + std::string(Key) + "\"";
    std::size_t Pos = Text.find(Pattern);
    if (Pos == std::string_view::npos) { return false; }
    Pos = Text.find(':', Pos + Pattern.size());
    if (Pos == std::string_view::npos) { return false; }
    ++Pos;
    while (Pos < Text.size() && std::isspace(static_cast<unsigned char>(Text[Pos]))) { ++Pos; }
    std::size_t End = Pos;
    while (End < Text.size() && (std::isdigit(static_cast<unsigned char>(Text[End]))
        || Text[End] == '.' || Text[End] == '-' || Text[End] == '+' || Text[End] == 'e' || Text[End] == 'E'))
    {
        ++End;
    }
    if (End == Pos) { return false; }
    try
    {
        Out = std::stod(std::string(Text.substr(Pos, End - Pos)));
        return true;
    }
    catch (...) { return false; }
}

[[nodiscard]] EAssetTextureFormat ParseTextureFormatName(std::string_view Name) noexcept
{
    if (Name == "RGBA8_UNorm")    { return EAssetTextureFormat::RGBA8_UNorm; }
    if (Name == "RGBA8_SRGB")     { return EAssetTextureFormat::RGBA8_SRGB; }
    if (Name == "RGBA16_Float")   { return EAssetTextureFormat::RGBA16_Float; }
    if (Name == "RGBA32_Float")   { return EAssetTextureFormat::RGBA32_Float; }
    if (Name == "BC1_UNorm")      { return EAssetTextureFormat::BC1_UNorm; }
    if (Name == "BC1_SRGB")       { return EAssetTextureFormat::BC1_SRGB; }
    if (Name == "BC7_UNorm")      { return EAssetTextureFormat::BC7_UNorm; }
    if (Name == "BC7_SRGB")       { return EAssetTextureFormat::BC7_SRGB; }
    if (Name == "ASTC_4x4_UNorm") { return EAssetTextureFormat::ASTC_4x4_UNorm; }
    if (Name == "ASTC_4x4_SRGB")  { return EAssetTextureFormat::ASTC_4x4_SRGB; }
    if (Name == "ASTC_6x6_UNorm") { return EAssetTextureFormat::ASTC_6x6_UNorm; }
    if (Name == "ASTC_6x6_SRGB")  { return EAssetTextureFormat::ASTC_6x6_SRGB; }
    return EAssetTextureFormat::Unknown;
}

[[nodiscard]] std::string SerializeMetaJson(const FAssetMetaSettings& Meta, bool MeshSource)
{
    std::ostringstream Os;
    Os << "{\n"
       << "  \"guid\": \"" << Meta.Guid.ToString() << "\",\n"
       << "  \"srgb\": " << (Meta.bSRGB ? "true" : "false") << ",\n"
       << "  \"normalMap\": " << (Meta.bIsNormalMap ? "true" : "false") << ",\n"
       << "  \"generateMipmaps\": " << (Meta.bGenerateMipmaps ? "true" : "false") << ",\n"
       << "  \"maxTextureSize\": " << Meta.MaxTextureSize << ",\n"
       << "  \"overrideFormat\": \"" << ToString(Meta.OverrideFormat) << "\",\n"
       << "  \"scaleFactor\": " << Meta.ScaleFactor << ",\n"
       << "  \"generateLods\": " << (Meta.bGenerateLods ? "true" : "false") << ",\n"
       << "  \"lodCount\": " << Meta.LodCount << ",\n"
       << "  \"generateMeshlets\": " << (Meta.bGenerateMeshlets ? "true" : "false") << ",\n"
       << "  \"flipUVs\": " << (Meta.bFlipUVs ? "true" : "false") << ",\n";
    if (MeshSource)
    {
        Os << "  \"defaultMaterials\": [";
        for (std::size_t I = 0; I < Meta.DefaultMaterials.size(); ++I)
        {
            if (I) { Os << ", "; }
            const auto Guid = Meta.DefaultMaterials[I];
            if (Guid.IsValid()) { Os << '"' << Guid.ToString() << '"'; }
            else { Os << "null"; }
        }
        Os << "],\n";
    }
    Os << "  \"audioPageFrames\": " << Meta.AudioPageFrames << ",\n"
       << "  \"forceMono\": " << (Meta.bForceMono ? "true" : "false") << ",\n"
       << "  \"compression\": \"" << (Meta.Compression == EAssetCompressionType::LZ4 ? "LZ4" : "None") << "\",\n"
       << "  \"reflectedTypeName\": \"" << Meta.ReflectedTypeName << "\"\n"
       << "}\n";
    return Os.str();
}

} // namespace

EAssetType DetectAssetTypeFromExtension(const std::filesystem::path& SourcePath)
{
    const std::string Ext = Detail::ToLowerAscii(Detail::PathToUtf8(SourcePath.extension()));
    if (Ext == ".png" || Ext == ".jpg" || Ext == ".jpeg" || Ext == ".tga"
        || Ext == ".bmp" || Ext == ".hdr" || Ext == ".psd" || Ext == ".gif")
    {
        return EAssetType::Texture;
    }
    if (Ext == ".gltf" || Ext == ".glb" || Ext == ".fbx" || Ext == ".obj"
        || Ext == ".dae" || Ext == ".ply" || Ext == ".stl")
    {
        return EAssetType::StaticMesh; // Upgraded to SkeletalMesh automatically if bones exist
    }
    if (Ext == ".wav" || Ext == ".mp3" || Ext == ".flac" || Ext == ".ogg")
    {
        return EAssetType::AudioClip;
    }
    if (Ext == ".json" || Ext == ".marc" || Ext == ".mmat" || Ext == ".mcell" || Ext == ".mdata")
    {
        return EAssetType::DataAsset;
    }
    return EAssetType::Unknown;
}

bool LoadOrCreateMeta(const std::filesystem::path& SourcePath,
    std::string_view CanonicalVirtualBase,
    FAssetMetaSettings& OutMeta,
    bool bWriteIfMissing,
    std::string& OutError)
{
    OutMeta = FAssetMetaSettings{};
    OutMeta.Guid = FAssetGuid::FromPath(CanonicalVirtualBase);

    const bool MeshSource = DetectAssetTypeFromExtension(SourcePath) == EAssetType::StaticMesh;
    const std::filesystem::path MetaPath = SourcePath.string() + ".meta";
    std::error_code Ec;
    if (std::filesystem::is_regular_file(MetaPath, Ec) && !Ec)
    {
        std::vector<std::byte> Bytes;
        if (!Detail::ReadPhysicalFile(MetaPath, Bytes, OutError))
        {
            return false;
        }
        const std::string_view Text(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());

        std::string StrVal;
        if (ExtractJsonStringField(Text, "guid", StrVal))
        {
            FAssetGuid Parsed{};
            if (FAssetGuid::Parse(StrVal, Parsed) && Parsed.IsValid())
            {
                OutMeta.Guid = Parsed;
            }
        }
        if (MeshSource && !ReadDefaultMaterials(Text, OutMeta))
        {
            OutError = "defaultMaterials must contain null or valid material GUIDs distinct from the mesh";
            return false;
        }
        (void)ExtractJsonBoolField(Text, "srgb", OutMeta.bSRGB);
        (void)ExtractJsonBoolField(Text, "normalMap", OutMeta.bIsNormalMap);
        (void)ExtractJsonBoolField(Text, "generateMipmaps", OutMeta.bGenerateMipmaps);
        double Num = 0.0;
        if (ExtractJsonDoubleField(Text, "maxTextureSize", Num) && Num >= 0.0)
        {
            OutMeta.MaxTextureSize = static_cast<std::uint32_t>(Num);
        }
        if (ExtractJsonStringField(Text, "overrideFormat", StrVal))
        {
            OutMeta.OverrideFormat = ParseTextureFormatName(StrVal);
        }
        if (ExtractJsonDoubleField(Text, "scaleFactor", Num) && Num > 0.0)
        {
            OutMeta.ScaleFactor = static_cast<float>(Num);
        }
        (void)ExtractJsonBoolField(Text, "generateLods", OutMeta.bGenerateLods);
        if (ExtractJsonDoubleField(Text, "lodCount", Num) && Num >= 1.0)
        {
            OutMeta.LodCount = static_cast<std::uint32_t>(std::min(Num, 4.0));
        }
        (void)ExtractJsonBoolField(Text, "generateMeshlets", OutMeta.bGenerateMeshlets);
        (void)ExtractJsonBoolField(Text, "flipUVs", OutMeta.bFlipUVs);
        if (ExtractJsonDoubleField(Text, "audioPageFrames", Num) && Num >= 256.0)
        {
            OutMeta.AudioPageFrames = static_cast<std::uint32_t>(Num);
        }
        (void)ExtractJsonBoolField(Text, "forceMono", OutMeta.bForceMono);
        if (ExtractJsonStringField(Text, "compression", StrVal))
        {
            OutMeta.Compression = (StrVal == "None")
                ? EAssetCompressionType::None : EAssetCompressionType::LZ4;
        }
        (void)ExtractJsonStringField(Text, "reflectedTypeName", OutMeta.ReflectedTypeName);
        return true;
    }

    if (bWriteIfMissing)
    {
        const std::string Json = SerializeMetaJson(OutMeta, MeshSource);
        const std::span<const std::byte> Span(
            reinterpret_cast<const std::byte*>(Json.data()), Json.size());
        if (!Detail::WritePhysicalFile(MetaPath, Span, OutError))
        {
            return false;
        }
    }
    return true;
}

FCompileResult CompileSingleFile(const std::filesystem::path& SourcePath,
    const std::filesystem::path& SourceRoot,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options)
{
    FCompileResult Result{};
    std::error_code Ec;
    std::filesystem::path RelPath = std::filesystem::relative(SourcePath, SourceRoot, Ec);
    if (Ec || RelPath.empty() || Detail::PathToUtf8(RelPath).rfind("..", 0) == 0)
    {
        RelPath = SourcePath.filename();
    }

    EAssetType Type = DetectAssetTypeFromExtension(SourcePath);
    if (Type == EAssetType::Unknown)
    {
        Result.Error = "unsupported source extension: " + Detail::PathToUtf8(SourcePath);
        return Result;
    }

    std::filesystem::path RelOutBase = RelPath;
    RelOutBase.replace_extension(".masset");
    const std::string CanonicalVirtualBase = Detail::BuildVirtualPath(Options.VirtualRoot, RelOutBase);

    FAssetMetaSettings Meta{};
    if (!LoadOrCreateMeta(SourcePath, CanonicalVirtualBase, Meta, Options.bWriteSidecarMeta, Result.Error))
    {
        return Result;
    }
    if (!Options.bEnableCompression)
    {
        Meta.Compression = EAssetCompressionType::None;
    }
    if (Meta.ExplicitType != EAssetType::Unknown)
    {
        Type = Meta.ExplicitType;
    }

    std::vector<std::byte> SourceBytes;
    if (!Detail::ReadPhysicalFile(SourcePath, SourceBytes, Result.Error))
    {
        return Result;
    }

    bool bOk = false;
    switch (Type)
    {
    case EAssetType::Texture:
        bOk = Detail::CompileTextureAsset(SourcePath, SourceBytes, Meta, RelPath, OutputRoot,
            Options, Result.Outputs, Result.Error);
        break;
    case EAssetType::StaticMesh:
    case EAssetType::SkeletalMesh:
        bOk = Detail::CompileMeshOrRigAsset(SourcePath, SourceBytes, Meta, RelPath, OutputRoot,
            Options, Result.Outputs, Result.Error);
        break;
    case EAssetType::AudioClip:
        bOk = Detail::CompileAudioAsset(SourcePath, SourceBytes, Meta, RelPath, OutputRoot,
            Options, Result.Outputs, Result.Error);
        break;
    case EAssetType::DataAsset:
    case EAssetType::Material:
    case EAssetType::WorldCell:
        bOk = Detail::CompileDataAsset(SourcePath, SourceBytes, Meta, RelPath, OutputRoot,
            Options, Result.Outputs, Result.Error);
        break;
    default:
        Result.Error = "unsupported asset type";
        bOk = false;
        break;
    }

    Result.bSucceeded = bOk;
    return Result;
}

FDirectoryCompileSummary CompileDirectory(const std::filesystem::path& SourceRoot,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options,
    const std::filesystem::path& OptionalPakOutputPath)
{
    FDirectoryCompileSummary Summary{};
    std::error_code Ec;
    if (!std::filesystem::is_directory(SourceRoot, Ec) || Ec)
    {
        Summary.Errors.push_back("source root is not a directory: " + Detail::PathToUtf8(SourceRoot));
        Summary.Failures = 1;
        return Summary;
    }

    std::vector<std::filesystem::path> Sources;
    for (const auto& Entry : std::filesystem::recursive_directory_iterator(SourceRoot, Ec))
    {
        if (Ec) { break; }
        if (!Entry.is_regular_file()) { continue; }
        const std::string Ext = Detail::ToLowerAscii(Detail::PathToUtf8(Entry.path().extension()));
        if (Ext == ".meta") { continue; }
        if (DetectAssetTypeFromExtension(Entry.path()) != EAssetType::Unknown)
        {
            Sources.push_back(Entry.path());
        }
    }
    std::sort(Sources.begin(), Sources.end());

    for (const std::filesystem::path& Src : Sources)
    {
        ++Summary.SourceFilesProcessed;
        FCompileResult One = CompileSingleFile(Src, SourceRoot, OutputRoot, Options);
        if (!One.bSucceeded)
        {
            ++Summary.Failures;
            Summary.Errors.push_back(Detail::PathToUtf8(Src) + ": " + One.Error);
            continue;
        }
        for (const FCompiledAssetOutput& Out : One.Outputs)
        {
            ++Summary.AssetsProduced;
            if (Out.bDdcStepAHit) { ++Summary.DdcStepAHits; }
            if (Out.bDdcStepBHit) { ++Summary.DdcStepBHits; }
            Summary.Outputs.push_back(Out);
        }
    }

    if (Summary.Failures == 0u && !OptionalPakOutputPath.empty())
    {
        std::string PakErr;
        if (!PackageDirectoryToPak(OutputRoot, OptionalPakOutputPath, PakErr))
        {
            ++Summary.Failures;
            Summary.Errors.push_back("PackageDirectoryToPak: " + PakErr);
        }
    }

    Summary.bSucceeded = (Summary.Failures == 0u);
    return Summary;
}

bool PackageDirectoryToPak(const std::filesystem::path& CookedRoot,
    const std::filesystem::path& PakOutputPath,
    std::string& OutError)
{
    std::error_code Ec;
    if (!std::filesystem::is_directory(CookedRoot, Ec) || Ec)
    {
        OutError = "cooked root directory does not exist";
        return false;
    }

    struct FPakItem
    {
        std::string            RelPath;
        std::vector<std::byte> Bytes;
        std::uint64_t          Hash64 = 0;
        std::uint64_t          Offset = 0;
    };

    std::vector<FPakItem> Items;
    for (const auto& Entry : std::filesystem::recursive_directory_iterator(CookedRoot, Ec))
    {
        if (Ec) { break; }
        if (!Entry.is_regular_file()) { continue; }
        const std::filesystem::path Rel = std::filesystem::relative(Entry.path(), CookedRoot, Ec);
        if (Ec) { continue; }
        FPakItem Item{};
        Item.RelPath = Detail::PathToUtf8(Rel);
        if (!Detail::ReadPhysicalFile(Entry.path(), Item.Bytes, OutError))
        {
            return false;
        }
        Item.Hash64 = ComputeAssetHash64(Item.Bytes.data(), Item.Bytes.size());
        Items.push_back(std::move(Item));
    }

    if (Items.empty())
    {
        OutError = "no files found in cooked directory to package";
        return false;
    }

    std::sort(Items.begin(), Items.end(),
        [](const FPakItem& A, const FPakItem& B) { return A.RelPath < B.RelPath; });

    // Build VFS `.mpak` v1 binary image (exact wire format of `Plugins/Common/VFS/Private/PakFormat.h`).
    static constexpr std::array<std::byte, 4> KPakMagic = {
        std::byte{ 'M' }, std::byte{ 'P' }, std::byte{ 'A' }, std::byte{ 'K' }
    };
    static constexpr std::uint32_t KPakVersion        = 1u;
    static constexpr std::size_t   KPakHeaderBytes    = 32u;
    static constexpr std::size_t   KPakTocFixedBytes  = 32u;
    static constexpr std::uint32_t KPakCompNone       = 0u;

    std::uint64_t Cursor   = KPakHeaderBytes;
    std::uint64_t TocBytes = 0;
    for (FPakItem& Item : Items)
    {
        Item.Offset = Cursor;
        Cursor     += static_cast<std::uint64_t>(Item.Bytes.size());
        TocBytes   += KPakTocFixedBytes + static_cast<std::uint64_t>(Item.RelPath.size());
    }
    const std::uint64_t TocOffset = Cursor;

    std::vector<std::byte> Image;
    Image.reserve(static_cast<std::size_t>(TocOffset + TocBytes));
    FAssetBinaryWriter W(Image);

    // 32-byte Pak header: Magic[4], Version(u32), Flags(u32), EntryCount(u32), TocOffset(u64), TocBytes(u64)
    W.WriteBytes(KPakMagic);
    W.WriteU32(KPakVersion);
    W.WriteU32(0u);
    W.WriteU32(static_cast<std::uint32_t>(Items.size()));
    W.WriteU64(TocOffset);
    W.WriteU64(TocBytes);

    // Payloads
    for (const FPakItem& Item : Items)
    {
        W.WriteBytes(Item.Bytes);
    }

    // TOC: PathLen(u32), Path[PathLen], Offset(u64), Size(u64), Comp(u32), Hash64(u64) — 32 fixed bytes
    for (const FPakItem& Item : Items)
    {
        W.WriteU32(static_cast<std::uint32_t>(Item.RelPath.size()));
        W.WriteBytes(std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(Item.RelPath.data()), Item.RelPath.size()));
        W.WriteU64(Item.Offset);
        W.WriteU64(static_cast<std::uint64_t>(Item.Bytes.size()));
        W.WriteU32(KPakCompNone);
        W.WriteU64(Item.Hash64);
    }

    return Detail::WritePhysicalFile(PakOutputPath, Image, OutError);
}

} // namespace Maho::AssetCompiler
