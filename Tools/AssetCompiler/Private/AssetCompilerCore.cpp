// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Core single-pass AssetCompiler driver: `.meta` JSON read/write, two-level DDC,
///        LZ4 chunk encoding, directory traversal, and VFS `.mpak` v1 packaging.
#include "CompilerInternal.h"
#include <Asset/SceneAssetCodec.h>
#include <Material/SurfaceAsset.h>

#include <lz4.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <system_error>
#include <unordered_set>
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
    std::vector<std::byte>& OutBytes, std::string& OutError, std::size_t MaxBytes)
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
    if (static_cast<std::uintmax_t>(Size) > MaxBytes)
    {
        OutError = "file exceeds the permitted size: " + PathToUtf8(Path.filename());
        return false;
    }
    if (Size > static_cast<std::streamoff>(SceneAssetCodecDetail::MaxBytes)
        && ToLowerAscii(PathToUtf8(Path.extension())) == ".mcell")
    {
        OutError = "scene source exceeds the MCEL size limit";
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
    F.close();
    if (!F) { OutError = "failed to finish writing output file: " + PathToUtf8(Path); return false; }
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
    std::uint64_t KeyHash, std::vector<std::byte>& OutBytes, std::size_t MaxBytes)
{
    if (DdcDir.empty()) { return false; }
    const std::filesystem::path File = DdcDir / Bucket / (Hex64(KeyHash) + ".ddc");
    std::error_code Ec;
    if (!std::filesystem::is_regular_file(File, Ec) || Ec) { return false; }
    std::string Ignored;
    return ReadPhysicalFile(File, OutBytes, Ignored, MaxBytes);
}

void DdcStore(const std::filesystem::path& DdcDir, std::string_view Bucket,
    std::uint64_t KeyHash, std::span<const std::byte> Bytes)
{
    if (DdcDir.empty()) { return; }
    namespace Fs = std::filesystem;
    const auto Folder = DdcDir / Bucket;
    const auto Name = Hex64(KeyHash);
    const auto File = Folder / (Name + ".ddc");
    // Two output roots can share a cache. A reader may see the old entry
    // or a miss, never a truncated file. A collision or blocked replacement
    // only costs a cache miss. Never clean another writer's draft.
    const auto Draft = Folder / (".write-" + Name + "-"
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto Incoming = Draft / "data";
    std::error_code Ec;
    Fs::create_directories(Folder, Ec);
    if (Ec || !Fs::create_directory(Draft, Ec)) return;
    struct FCleanup
    {
        const Fs::path& Incoming;
        const Fs::path& Draft;
        ~FCleanup()
        {
            std::error_code Ignored;
            Fs::remove(Incoming, Ignored);
            Fs::remove(Draft, Ignored);
        }
    } Guard{Incoming, Draft};
    std::string Ignored;
    if (WritePhysicalFile(Incoming, Bytes, Ignored)) Fs::rename(Incoming, File, Ec);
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
    Pos = Text.find_first_not_of(" \r\n\t", Pos + Pattern.size());
    if (Pos == std::string_view::npos || Text[Pos] != ':') { return false; }
    Pos = Text.find_first_not_of(" \r\n\t", Pos + 1u);
    if (Pos == std::string_view::npos || Text[Pos] != '"') { return false; }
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
    if (Ext == ".mcell") { return EAssetType::WorldCell; }
    if (Ext == ".mtlx") { return EAssetType::Material; }
    if (Ext == ".json" || Ext == ".marc" || Ext == ".mmat" || Ext == ".mdata")
    {
        return EAssetType::DataAsset;
    }
    return EAssetType::Unknown;
}

namespace
{
// The scene exporter owns the identity. Keep it across renames and reuse
// the exact runtime codec's validation and direct-dependency rules.
bool ReadCellDefinition(std::span<const std::byte> Bytes, FAssetMetaSettings& Meta, std::string& Error)
{
    if (Bytes.empty()) { Error = "empty .mcell"; return false; }
    std::string_view Text(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
    if (Text.starts_with("MARC")) { return true; }
    if (Text.starts_with("\xEF\xBB\xBF")) { Text.remove_prefix(3); }
    const auto First = Text.find_first_not_of(" \r\n\t");
    if (First != Text.npos && (Text[First] == '{' || Text[First] == '[') && Text.find('\0') == Text.npos)
    {
        return true; // Existing JSON world cells keep their original encoding.
    }
    FSceneAsset Scene;
    if (!DeserializeSceneAsset(Bytes, Scene))
    {
        Error = "invalid MCEL scene bytes, version or checksum";
        return false;
    }
    if (!CollectSceneAssetDependencies(Scene, Meta.ExtraDependencies))
    {
        Error = "invalid or excessive direct scene dependencies";
        return false;
    }
    Meta.Guid = Scene.Guid;
    Meta.ExplicitType = EAssetType::WorldCell;
    Meta.ReflectedTypeName = SceneAssetCodecDetail::TypeTag;
    return true;
}

// Optional fields use the same defaults as ordinary texture compilation.
// An explicitly malformed identity or color setting must never silently pick
// a different texture. The AssetCompiler sidecar format is flat, UTF-8 JSON.
bool ReadMaterialMeta(std::string_view Text, FAssetMetaSettings& Meta, bool Texture, std::string& Error)
{
    if (Text.starts_with("\xEF\xBB\xBF")) { Text.remove_prefix(3); }
    constexpr std::string_view Space = " \r\n\t";
    const auto Begin = Text.find_first_not_of(Space);
    const auto End = Text.find_last_not_of(Space);
    if (Begin == Text.npos || Text[Begin] != '{' || Text[End] != '}' || Text.find('\0') != Text.npos
        || Text.find_first_of("{}[]", Begin + 1) != End)
    {
        Error = "expected a flat MaterialX .meta object";
        return false;
    }
    auto Field = [&](std::string_view Name, auto& Value)
    {
        const auto Key = "\"" + std::string(Name) + "\"";
        auto Pos = Text.find(Key);
        if (Pos == Text.npos) { return true; }
        if (Text.rfind(Key) != Pos) { return false; }
        Pos = Text.find_first_not_of(Space, Pos + Key.size());
        if (Pos == Text.npos || Text[Pos] != ':') { return false; }
        Pos = Text.find_first_not_of(Space, Pos + 1);
        if (Pos == Text.npos) { return false; }
        if constexpr (std::is_same_v<decltype(Value), bool&>)
        {
            if (!ExtractJsonBoolField(Text, Name, Value)) { return false; }
            Pos += Value ? 4u : 5u;
        }
        else
        {
            if (!ExtractJsonStringField(Text, Name, Value)) { return false; }
            Pos += Value.size() + 2u;
        }
        Pos = Text.find_first_not_of(Space, Pos);
        return Pos != Text.npos && (Text[Pos] == ',' || Text[Pos] == '}');
    };
    std::string Guid = Meta.Guid.ToString();
    if (!Field("guid", Guid) || !FAssetGuid::Parse(Guid, Meta.Guid) || !Meta.Guid.IsValid())
    {
        Error = "invalid MaterialX .meta GUID";
        return false;
    }
    if (Texture)
    {
        std::string Format = "Unknown";
        if (!Field("srgb", Meta.bSRGB) || !Field("normalMap", Meta.bIsNormalMap)
            || !Field("overrideFormat", Format))
        {
            Error = "invalid MaterialX texture color settings";
            return false;
        }
        Meta.OverrideFormat = ParseTextureFormatName(Format);
        if (Meta.OverrideFormat == EAssetTextureFormat::Unknown && Format != "Unknown")
        {
            Error = "invalid MaterialX texture overrideFormat";
            return false;
        }
        return true;
    }
    std::string Tag, Compression = "LZ4";
    if (!Field("reflectedTypeName", Tag) || (!Tag.empty() && Tag != Meta.ReflectedTypeName)
        || !Field("compression", Compression) || (Compression != "None" && Compression != "LZ4"))
    {
        Error = "invalid MaterialX .meta type or compression";
        return false;
    }
    if (Compression == "None") { Meta.Compression = EAssetCompressionType::None; }
    return true;
}

bool ResolveSourceMeta(const std::filesystem::path& SourcePath,
    std::string_view CanonicalVirtualBase,
    std::span<const std::byte> Source,
    FAssetMetaSettings& OutMeta,
    bool bWriteIfMissing,
    std::string& OutError,
    bool TextureDependency = false)
{
    OutMeta = FAssetMetaSettings{};
    OutMeta.Guid = FAssetGuid::FromPath(CanonicalVirtualBase);

    const auto SourceType = DetectAssetTypeFromExtension(SourcePath);
    const bool MaterialX = SourceType == EAssetType::Material;
    if (MaterialX)
    {
        OutMeta.ExplicitType = EAssetType::Material;
        OutMeta.ReflectedTypeName = SurfaceAssetDetail::TypeTag;
    }
    const bool MeshSource = SourceType == EAssetType::StaticMesh;
    if (SourceType == EAssetType::WorldCell && !ReadCellDefinition(Source, OutMeta, OutError)) { return false; }
    const bool Scene = OutMeta.ExplicitType == EAssetType::WorldCell;
    auto MetaPath = SourcePath;
    MetaPath += ".meta";
    std::error_code Ec;
    if (MaterialX || TextureDependency)
    {
        const auto Status = std::filesystem::symlink_status(MetaPath, Ec);
        if (Status.type() != std::filesystem::file_type::not_found && (Ec || !std::filesystem::is_regular_file(Status)))
        {
            OutError = "MaterialX requires a regular .meta file";
            return false;
        }
    }
    if (std::filesystem::is_regular_file(MetaPath, Ec) && !Ec)
    {
        std::vector<std::byte> Bytes;
        if (!Detail::ReadPhysicalFile(MetaPath, Bytes, OutError, MaterialX || TextureDependency ? 65536u : SIZE_MAX))
        {
            return false;
        }
        const std::string_view Text(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
        if (MaterialX || TextureDependency) { return ReadMaterialMeta(Text, OutMeta, TextureDependency, OutError); }

        std::string StrVal;
        const bool HasGuid = ExtractJsonStringField(Text, "guid", StrVal);
        if (Scene)
        {
            FAssetGuid Guid{};
            if (!HasGuid || Text.find("\"guid\"") != Text.rfind("\"guid\"")
                || !FAssetGuid::Parse(StrVal, Guid) || Guid != OutMeta.Guid)
            {
                OutError = "scene .meta GUID missing or different from MCEL identity";
                return false;
            }
            std::string Tag;
            constexpr std::string_view TagField = "\"reflectedTypeName\"";
            if (Text.find(TagField) != Text.npos && (Text.find(TagField) != Text.rfind(TagField)
                || !ExtractJsonStringField(Text, "reflectedTypeName", Tag)
                || (!Tag.empty() && Tag != OutMeta.ReflectedTypeName)))
            {
                OutError = "scene .meta type conflicts with MCEL";
                return false;
            }
            constexpr std::string_view CompressionField = "\"compression\"";
            if (Text.find(CompressionField) != Text.npos)
            {
                if (Text.find(CompressionField) != Text.rfind(CompressionField)
                    || !ExtractJsonStringField(Text, "compression", StrVal))
                {
                    OutError = "invalid scene .meta compression";
                    return false;
                }
                if (StrVal == "None") { OutMeta.Compression = EAssetCompressionType::None; }
                else if (StrVal != "LZ4") { OutError = "unsupported scene .meta compression"; return false; }
            }
            return true;
        }
        if (HasGuid)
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

} // namespace

bool Detail::LoadMaterialTextureMeta(const std::filesystem::path& Path, std::string_view VirtualPath,
    FAssetMetaSettings& Meta, std::string& Error)
{
    return ResolveSourceMeta(Path, VirtualPath, {}, Meta, false, Error, true);
}

bool LoadOrCreateMeta(const std::filesystem::path& SourcePath,
    std::string_view CanonicalVirtualBase, FAssetMetaSettings& OutMeta,
    bool bWriteIfMissing, std::string& OutError)
{
    std::vector<std::byte> Bytes;
    if (DetectAssetTypeFromExtension(SourcePath) == EAssetType::WorldCell
        && !Detail::ReadPhysicalFile(SourcePath, Bytes, OutError)) { return false; }
    return ResolveSourceMeta(SourcePath, CanonicalVirtualBase, Bytes, OutMeta, bWriteIfMissing, OutError);
}

FCompileResult CompileSingleFile(const std::filesystem::path& SourcePath,
    const std::filesystem::path& SourceRoot,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options)
{
    FCompileResult Result{};
    std::error_code Ec;
    EAssetType Type = DetectAssetTypeFromExtension(SourcePath);
    const bool MaterialX = Type == EAssetType::Material;
    const auto Root = MaterialX && SourceRoot.empty() ? std::filesystem::path(".") : SourceRoot;
    std::filesystem::path RelPath = std::filesystem::relative(SourcePath, Root, Ec);
    if (MaterialX && (Ec || RelPath.empty() || RelPath.has_root_path() || *RelPath.begin() == ".."))
    {
        Result.Error = "MaterialX document must be inside the source root";
        return Result;
    }
    if (Ec || RelPath.empty() || Detail::PathToUtf8(RelPath).rfind("..", 0) == 0)
    {
        RelPath = SourcePath.filename();
    }

    if (Type == EAssetType::Unknown)
    {
        Result.Error = "unsupported source extension: " + Detail::PathToUtf8(SourcePath);
        return Result;
    }

    std::filesystem::path RelOutBase = RelPath;
    RelOutBase.replace_extension(".masset");
    const std::string CanonicalVirtualBase = Detail::BuildVirtualPath(Options.VirtualRoot, RelOutBase);

    std::vector<std::byte> SourceBytes, CookedSurface;
    FAssetMetaSettings Meta{};
    if (!Detail::ReadPhysicalFile(SourcePath, SourceBytes, Result.Error, MaterialX ? 4u * 1024u * 1024u : SIZE_MAX)
        || !ResolveSourceMeta(SourcePath, CanonicalVirtualBase, SourceBytes, Meta,
            !MaterialX && Options.bWriteSidecarMeta, Result.Error))
    {
        return Result;
    }
    if (MaterialX)
    {
        if (!Detail::PrepareMaterialX(SourcePath, Root, SourceBytes, Options, Meta, CookedSurface, Result.Error))
        {
            return Result;
        }
        auto Sidecar = SourcePath;
        Sidecar += ".meta";
        if (Options.bWriteSidecarMeta && !std::filesystem::exists(Sidecar, Ec))
        {
            const auto Json = SerializeMetaJson(Meta, false);
            if (!Detail::WritePhysicalFile(Sidecar, std::as_bytes(std::span(Json)), Result.Error)) { return Result; }
        }
    }
    if (!Options.bEnableCompression)
    {
        Meta.Compression = EAssetCompressionType::None;
    }
    if (Meta.ExplicitType != EAssetType::Unknown)
    {
        Type = Meta.ExplicitType;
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
            Options, Result.Outputs, Result.Error, CookedSurface);
        break;
    default:
        Result.Error = "unsupported asset type";
        bOk = false;
        break;
    }

    Result.bSucceeded = bOk;
    return Result;
}

namespace
{
// A loose VFS mount scans the whole directory. An older alias of a renamed
// scene can otherwise win by enumeration order. Never delete unrelated files.
bool CheckLooseScenes(const std::filesystem::path& Root, std::span<const FCompiledAssetOutput> Outputs,
    std::string& Error)
{
    std::unordered_set<FAssetGuid, FAssetGuidHasher> Scenes;
    for (const auto& Out : Outputs)
    {
        if (Out.AssetType == EAssetType::WorldCell) { Scenes.insert(Out.Guid); }
    }
    if (Scenes.empty()) { return true; }
    std::unordered_set<std::filesystem::path> Current;
    for (const auto& Out : Outputs) { Current.insert(Out.OutputFilePath.lexically_normal()); }
    std::error_code Ec;
    for (std::filesystem::recursive_directory_iterator It(Root, Ec), End; !Ec && It != End; It.increment(Ec))
    {
        const auto& Path = It->path();
        if (Current.erase(Path.lexically_normal())
            || Detail::ToLowerAscii(Detail::PathToUtf8(Path.extension())) != ".masset") { continue; }
        if (!It->is_regular_file(Ec)) { if (Ec) { break; } continue; }
        std::array<std::byte, KAssetFixedHeaderBytes> Prefix{};
        FAssetFixedHeaderInfo Fixed;
        std::ifstream File(Path, std::ios::binary);
        if (!File.read(reinterpret_cast<char*>(Prefix.data()), Prefix.size())
            || !PeekAssetFixedHeader(Prefix, Fixed) || Scenes.contains(Fixed.Guid))
        {
            Error = "unreadable or duplicate loose scene identity, use a clean output directory: "
                + Detail::PathToUtf8(Path);
            return false;
        }
    }
    if (Ec) { Error = Ec.message(); return false; }
    if (!Current.empty())
    {
        Error = "missing or aliased loose asset path, use a clean output directory";
        return false;
    }
    return true;
}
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
    for (std::filesystem::recursive_directory_iterator It(SourceRoot, Ec), End; !Ec && It != End; It.increment(Ec))
    {
        const auto& Entry = *It;
        if (!Entry.is_regular_file(Ec)) { if (Ec) { break; } continue; }
        const std::string Ext = Detail::ToLowerAscii(Detail::PathToUtf8(Entry.path().extension()));
        if (Ext == ".meta") { continue; }
        if (DetectAssetTypeFromExtension(Entry.path()) != EAssetType::Unknown)
        {
            Sources.push_back(Entry.path());
        }
    }
    if (Ec)
    {
        Summary.Errors.push_back("cannot enumerate all sources: " + Ec.message());
        Summary.Failures = 1;
        return Summary;
    }
    std::sort(Sources.begin(), Sources.end());

    // Reject aliases before creating sidecars or overwriting a primary output.
    std::unordered_set<std::string> Paths;
    for (const auto& Src : Sources)
    {
        auto Output = Src.lexically_relative(SourceRoot);
        Output.replace_extension(".masset");
        if (!Paths.insert(Detail::ToLowerAscii(Detail::PathToUtf8(Output))).second)
        {
            Summary.Errors.push_back("duplicate primary output: " + Detail::PathToUtf8(Output));
            ++Summary.Failures;
        }
    }
    if (Summary.Failures != 0) { return Summary; }

    // Check the actual manifest too. It includes generated companions.
    Paths.clear();
    std::unordered_set<FAssetGuid, FAssetGuidHasher> Identities;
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
            if (!Identities.insert(Out.Guid).second || !Paths.insert(Detail::ToLowerAscii(Out.VirtualPath)).second)
            {
                Summary.Errors.push_back("conflicting asset GUID or path: " + Out.VirtualPath);
                ++Summary.Failures;
            }
            ++Summary.AssetsProduced;
            if (Out.bDdcStepAHit) { ++Summary.DdcStepAHits; }
            if (Out.bDdcStepBHit) { ++Summary.DdcStepBHits; }
            Summary.Outputs.push_back(Out);
        }
    }

    if (Summary.Failures == 0u && OptionalPakOutputPath.empty())
    {
        std::string Error;
        if (!CheckLooseScenes(OutputRoot, Summary.Outputs, Error))
        {
            ++Summary.Failures;
            Summary.Errors.push_back(std::move(Error));
        }
    }
    else if (Summary.Failures == 0u)
    {
        std::string PakErr;
        if (!Detail::PackageOutputs(OutputRoot, Summary.Outputs, OptionalPakOutputPath, PakErr))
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

    std::vector<FCompiledAssetOutput> Files;
    for (std::filesystem::recursive_directory_iterator It(CookedRoot, Ec), End; !Ec && It != End; It.increment(Ec))
    {
        if (It->is_regular_file(Ec)) { Files.emplace_back().OutputFilePath = It->path(); }
        if (Ec) { break; }
    }
    if (Ec) { OutError = Ec.message(); return false; }
    return Detail::PackageOutputs(CookedRoot, Files, PakOutputPath, OutError);
}

bool Detail::PackageOutputs(const std::filesystem::path& CookedRoot, std::span<const FCompiledAssetOutput> Files,
    const std::filesystem::path& PakOutputPath, std::string& OutError)
{
    struct FPakItem
    {
        std::string            RelPath;
        std::vector<std::byte> Bytes;
        std::uint64_t          Hash64 = 0;
        std::uint64_t          Offset = 0;
    };

    // VFS v1 accepts up to 262144 distinct entries and 1024 bytes per path.
    if (Files.size() > 262144u) { OutError = "too many package entries"; return false; }
    std::vector<FPakItem> Items;
    for (const auto& Output : Files)
    {
        const auto& File = Output.OutputFilePath;
        const auto Rel = File.lexically_relative(CookedRoot);
        if (Rel.empty() || Rel.is_absolute() || Rel != Rel.lexically_normal() || *Rel.begin() == "..")
        {
            OutError = "invalid package entry path";
            return false;
        }
        FPakItem Item{};
        Item.RelPath = Detail::PathToUtf8(Rel);
        if (Item.RelPath.size() > 1024 || Item.RelPath.find_first_of(":\\") != std::string::npos)
        {
            OutError = "unsupported package entry path";
            return false;
        }
        if (!Detail::ReadPhysicalFile(File, Item.Bytes, OutError))
        {
            return false;
        }
        // Two distinct paths in the source tree can alias on the host file
        // system. Check the bytes that will be packed against the manifest.
        FAssetFixedHeaderInfo Fixed;
        if (Output.Guid.IsValid() && (!PeekAssetFixedHeader(Item.Bytes, Fixed) || Fixed.Guid != Output.Guid))
        {
            OutError = "package file does not match the compiled GUID: " + Item.RelPath;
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
    for (std::size_t I = 1; I < Items.size(); ++I)
    {
        if (Items[I - 1].RelPath == Items[I].RelPath) { OutError = "duplicate package path"; return false; }
    }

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
