// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/IAsset.h>
#include <Asset/SceneAsset.h>

#include <array>
#include <cmath>
#include <set>
#include <span>
#include <string_view>
#include <utility>

namespace Maho
{
inline constexpr std::uint32_t KSceneAssetSchemaVersion = 1;

namespace SceneAssetCodecDetail
{
inline constexpr std::uint32_t Magic = 0x4c45434du; // MCEL, little-endian
inline constexpr std::string_view TypeTag = "Maho.SceneAsset";
inline constexpr std::size_t MaxBytes = 128u << 20;
inline constexpr std::size_t MaxName = 1024;
inline constexpr std::size_t MaxString = 1u << 20;
inline constexpr std::size_t MaxPath = 256;

// Counts share a budget, including those nested under nodes and components.
// A short file cannot reserve an entire budget with just a forged count.
struct FRecordBudget
{
    std::size_t Remaining = 1'000'000;

    bool WriteCount(FAssetBinaryWriter& W, std::size_t Count)
    {
        if (Count > Remaining || W.Size() > MaxBytes) { return false; }
        Remaining -= Count;
        W.WriteU32(static_cast<std::uint32_t>(Count));
        return true;
    }

    template <typename T>
    bool ReadCount(FAssetBinaryReader& R, std::vector<T>& Items, std::size_t MinBytes)
    {
        std::uint32_t Count = 0;
        if (!R.ReadU32(Count) || Count > Remaining || Count > R.Remaining() / MinBytes) { return false; }
        Remaining -= Count;
        Items.resize(Count);
        return true;
    }
};

inline bool WriteName(FAssetBinaryWriter& W, std::string_view Text, bool Optional = false)
{
    if ((!Optional && Text.empty()) || Text.size() > MaxName || W.Size() > MaxBytes) { return false; }
    W.WriteString(Text);
    return true;
}

inline bool ReadName(FAssetBinaryReader& R, std::string& Text, bool Optional = false)
{
    return R.ReadString(Text, MaxName) && (Optional || !Text.empty());
}

inline bool ReadBool(FAssetBinaryReader& R, bool& Value)
{
    std::uint8_t Byte = 0;
    if (!R.ReadU8(Byte) || Byte > 1) { return false; }
    Value = Byte != 0;
    return true;
}

// Tags are wire constants, independent of the order of FSceneValue alternatives.
enum EValueTag : std::uint8_t { Boolean = 1, Integer = 2, Number = 3, String = 4, Asset = 5 };

inline bool WriteField(FAssetBinaryWriter& W, const FSceneField& Field)
{
    if (!WriteName(W, Field.Name)) { return false; }
    if (const auto* B = std::get_if<bool>(&Field.Value))
    {
        W.WriteU8(Boolean);
        W.WriteU8(*B ? 1u : 0u);
    }
    else if (const auto* I = std::get_if<std::int64_t>(&Field.Value))
    {
        W.WriteU8(Integer);
        W.WriteU64(static_cast<std::uint64_t>(*I));
    }
    else if (const auto* D = std::get_if<double>(&Field.Value))
    {
        if (!std::isfinite(*D)) { return false; }
        W.WriteU8(Number);
        W.WriteF64(*D);
    }
    else if (const auto* S = std::get_if<std::string>(&Field.Value))
    {
        if (S->size() > MaxString) { return false; }
        W.WriteU8(String);
        W.WriteString(*S);
    }
    else if (const auto* G = std::get_if<FAssetGuid>(&Field.Value))
    {
        W.WriteU8(Asset);
        W.WriteGuid(*G);
    }
    else { return false; }
    return true;
}

inline bool ReadField(FAssetBinaryReader& R, FSceneField& Field)
{
    std::uint8_t Tag = 0;
    if (!ReadName(R, Field.Name) || !R.ReadU8(Tag)) { return false; }
    switch (Tag)
    {
    case Boolean: return ReadBool(R, Field.Value.emplace<bool>());
    case Integer:
    {
        std::uint64_t Bits = 0;
        if (!R.ReadU64(Bits)) { return false; }
        Field.Value = static_cast<std::int64_t>(Bits);
        return true;
    }
    case Number:
    {
        auto& D = Field.Value.emplace<double>();
        return R.ReadF64(D) && std::isfinite(D);
    }
    case String: return R.ReadString(Field.Value.emplace<std::string>(), MaxString);
    case Asset: return R.ReadGuid(Field.Value.emplace<FAssetGuid>());
    default: return false;
    }
}

inline bool WritePath(FAssetBinaryWriter& W, const FScenePath& Path)
{
    if (Path.empty() || Path.size() > MaxPath || W.Size() > MaxBytes) { return false; }
    W.WriteU32(static_cast<std::uint32_t>(Path.size()));
    for (auto Key : Path)
    {
        if (!Key) { return false; }
        W.WriteU64(Key);
    }
    return true;
}

inline bool ReadPath(FAssetBinaryReader& R, FScenePath& Path)
{
    std::uint32_t Count = 0;
    if (!R.ReadU32(Count) || !Count || Count > MaxPath || Count > R.Remaining() / 8u) { return false; }
    Path.resize(Count);
    for (auto& Key : Path) { if (!R.ReadU64(Key) || !Key) { return false; } }
    return true;
}

inline bool WriteNode(FAssetBinaryWriter& W, FRecordBudget& Budget, const FSceneNode& Node)
{
    if (!Node.Key) { return false; }
    W.WriteU64(Node.Key);
    W.WriteU64(Node.Parent);
    W.WriteGuid(Node.Prefab);
    for (auto D : Node.Local.Position) { if (!std::isfinite(D)) { return false; } W.WriteF64(D); }
    for (const auto V : {std::span<const float>(Node.Local.Rotation), std::span<const float>(Node.Local.Scale),
                         std::span<const float>(Node.HalfExtents)})
    {
        for (auto F : V) { if (!std::isfinite(F)) { return false; } W.WriteF32(F); }
    }
    W.WriteI32(Node.Local.Floor);

    if (!Budget.WriteCount(W, Node.Components.size())) { return false; }
    for (const auto& Component : Node.Components)
    {
        if (!WriteName(W, Component.Type) || !Component.Version) { return false; }
        W.WriteU32(Component.Version);
        if (!Budget.WriteCount(W, Component.Fields.size())) { return false; }
        for (const auto& Field : Component.Fields) { if (!WriteField(W, Field)) { return false; } }
    }
    if (!Budget.WriteCount(W, Node.Roles.size())) { return false; }
    for (const auto& Role : Node.Roles)
    {
        if (!WriteName(W, Role.Name) || !WriteName(W, Role.TargetType, true)) { return false; }
        W.WriteU8(Role.Required ? 1u : 0u);
    }
    return true;
}

inline bool ReadNode(FAssetBinaryReader& R, FRecordBudget& Budget, FSceneNode& Node)
{
    if (!R.ReadU64(Node.Key) || !Node.Key || !R.ReadU64(Node.Parent) || !R.ReadGuid(Node.Prefab)) { return false; }
    for (auto& D : Node.Local.Position) { if (!R.ReadF64(D) || !std::isfinite(D)) { return false; } }
    for (auto V : {std::span<float>(Node.Local.Rotation), std::span<float>(Node.Local.Scale),
                   std::span<float>(Node.HalfExtents)})
    {
        for (auto& F : V) { if (!R.ReadF32(F) || !std::isfinite(F)) { return false; } }
    }
    if (!R.ReadI32(Node.Local.Floor) || !Budget.ReadCount(R, Node.Components, 13)) { return false; }
    for (auto& Component : Node.Components)
    {
        if (!ReadName(R, Component.Type) || !R.ReadU32(Component.Version) || !Component.Version
            || !Budget.ReadCount(R, Component.Fields, 7)) { return false; }
        for (auto& Field : Component.Fields) { if (!ReadField(R, Field)) { return false; } }
    }
    if (!Budget.ReadCount(R, Node.Roles, 10)) { return false; }
    for (auto& Role : Node.Roles)
    {
        if (!ReadName(R, Role.Name) || !ReadName(R, Role.TargetType, true)
            || !ReadBool(R, Role.Required)) { return false; }
    }
    return true;
}
} // namespace SceneAssetCodecDetail

// Pure value conversions. No retained views, service lookups or shared mutable
// state. The caller keeps inputs immutable and exclusively owns the output.
// All failures preserve the previous output. Resolve references in Gameplay
// after loading all definitions, never while decoding an individual file.
[[nodiscard]] inline bool SerializeSceneAsset(const FSceneAsset& Scene, std::vector<std::byte>& Out) noexcept
try
{
    using namespace SceneAssetCodecDetail;
    if (!Scene.Guid.IsValid()) { return false; }
    std::vector<std::byte> Bytes;
    FAssetBinaryWriter W(Bytes);
    W.WriteU32(Magic);
    W.WriteU32(KSceneAssetSchemaVersion);
    W.WriteGuid(Scene.Guid);
    FRecordBudget Budget;
    if (!Budget.WriteCount(W, Scene.Nodes.size())) { return false; }
    Bytes.reserve(44u + 108u * Scene.Nodes.size());
    for (const auto& Node : Scene.Nodes) { if (!WriteNode(W, Budget, Node)) { return false; } }
    if (!Budget.WriteCount(W, Scene.Bindings.size())) { return false; }
    for (const auto& B : Scene.Bindings)
    {
        if (!WritePath(W, B.Source) || !WriteName(W, B.Role) || !WritePath(W, B.Target)) { return false; }
    }
    if (!Budget.WriteCount(W, Scene.Overrides.size())) { return false; }
    for (const auto& O : Scene.Overrides)
    {
        if (!WritePath(W, O.Target) || !WriteName(W, O.Type) || !WriteField(W, O.Field)) { return false; }
    }
    if (W.Size() > MaxBytes - 8u) { return false; }
    W.WriteU64(ComputeAssetHash64(Bytes.data(), Bytes.size()));
    Out.swap(Bytes);
    return true;
}
catch (...) { return false; }

[[nodiscard]] inline bool DeserializeSceneAsset(std::span<const std::byte> Bytes, FSceneAsset& Out) noexcept
try
{
    using namespace SceneAssetCodecDetail;
    if (Bytes.size() < 44u || Bytes.size() > MaxBytes) { return false; }
    FAssetBinaryReader Trailer(Bytes.last(8));
    std::uint64_t Hash = 0;
    Bytes = Bytes.first(Bytes.size() - 8u);
    if (!Trailer.ReadU64(Hash) || ComputeAssetHash64(Bytes.data(), Bytes.size()) != Hash) { return false; }
    FAssetBinaryReader R(Bytes);
    std::uint32_t Signature = 0, Version = 0;
    FRecordBudget Budget;
    FSceneAsset Scene;
    if (!R.ReadU32(Signature) || Signature != Magic || !R.ReadU32(Version) || Version != KSceneAssetSchemaVersion
        || !R.ReadGuid(Scene.Guid) || !Scene.Guid.IsValid() || !Budget.ReadCount(R, Scene.Nodes, 108)) { return false; }
    for (auto& Node : Scene.Nodes) { if (!ReadNode(R, Budget, Node)) { return false; } }
    if (!Budget.ReadCount(R, Scene.Bindings, 29)) { return false; }
    for (auto& B : Scene.Bindings)
    {
        if (!ReadPath(R, B.Source) || !ReadName(R, B.Role) || !ReadPath(R, B.Target)) { return false; }
    }
    if (!Budget.ReadCount(R, Scene.Overrides, 24)) { return false; }
    for (auto& O : Scene.Overrides)
    {
        if (!ReadPath(R, O.Target) || !ReadName(R, O.Type) || !ReadField(R, O.Field)) { return false; }
    }
    if (R.Remaining()) { return false; }
    Out = std::move(Scene);
    return true;
}
catch (...) { return false; }

// Only direct references are available in a single definition. Preserve
// defaults and overrides alike, deduplicate, and emit in GUID order.
[[nodiscard]] inline bool CollectSceneAssetDependencies(const FSceneAsset& Scene,
    std::vector<FAssetGuid>& Out) noexcept
try
{
    if (!Scene.Guid.IsValid()) { return false; }
    std::set<FAssetGuid> References;
    const auto Add = [&](FAssetGuid Guid)
    {
        if (Guid.IsValid()) { References.insert(Guid); }
        return References.size() <= KAssetMaxDependencies;
    };
    const auto AddField = [&](const FSceneField& Field)
    {
        const auto* Guid = std::get_if<FAssetGuid>(&Field.Value);
        return !Guid || Add(*Guid);
    };
    for (const auto& Node : Scene.Nodes)
    {
        if (!Add(Node.Prefab)) { return false; }
        for (const auto& Component : Node.Components)
        {
            for (const auto& Field : Component.Fields) { if (!AddField(Field)) { return false; } }
        }
    }
    for (const auto& O : Scene.Overrides) { if (!AddField(O.Field)) { return false; } }
    Out = std::vector<FAssetGuid>(References.begin(), References.end());
    return true;
}
catch (...) { return false; }

[[nodiscard]] inline bool BuildSceneAssetFileImage(const FSceneAsset& Scene, std::string_view VirtualPath,
    std::vector<std::byte>& Out) noexcept
try
{
    if (VirtualPath.empty() || VirtualPath.size() > KAssetMaxPathBytes
        || VirtualPath.find('\0') != std::string_view::npos) { return false; }
    FAssetHeader Header;
    Header.Guid = Scene.Guid;
    Header.AssetType = EAssetType::WorldCell;
    Header.TypeTag = SceneAssetCodecDetail::TypeTag;
    Header.SchemaVersion = KSceneAssetSchemaVersion;
    Header.VirtualPath = VirtualPath;
    std::array<FAssetChunkWriteInput, 2> Chunks;
    auto& [Meta, Blob] = Chunks;
    Blob.Kind = EAssetChunkKind::DataBlob;
    if (!SerializeSceneAsset(Scene, Blob.StoredBytes)
        || !CollectSceneAssetDependencies(Scene, Header.Dependencies)) { return false; }
    FDataAssetMeta Data;
    Data.Encoding = EAssetDataEncoding::Raw;
    Data.PayloadBytes = static_cast<std::uint32_t>(Blob.StoredBytes.size());
    Data.ReflectedTypeName = Header.TypeTag;
    SerializeDataAssetMeta(Data, Meta.StoredBytes);
    for (auto& Chunk : Chunks)
    {
        Chunk.UncompressedSize = Chunk.StoredBytes.size();
        Chunk.ContentHash64 = ComputeAssetHash64(Chunk.StoredBytes.data(), Chunk.StoredBytes.size());
    }
    Header.SourceHash64 = Blob.ContentHash64;
    std::vector<std::byte> Image;
    if (!BuildAssetFileImage(Header, Chunks, Image)) { return false; }
    Out.swap(Image);
    return true;
}
catch (...) { return false; }

// Call with an immutable resident object. IAssetService already verifies
// chunk hashes and decompresses the data before exposing it to the caller.
[[nodiscard]] inline bool ReadSceneAsset(const IAssetObject& Object, FSceneAsset& Out) noexcept
try
{
    const auto& Header = Object.GetHeader();
    if (Header.FormatVersion != KAssetFormatVersion || Header.AssetType != EAssetType::WorldCell
        || Object.GetAssetType() != Header.AssetType || Object.GetGuid() != Header.Guid
        || Header.TypeTag != SceneAssetCodecDetail::TypeTag || Header.SchemaVersion != KSceneAssetSchemaVersion
        || Header.Dependencies.size() > KAssetMaxDependencies || Header.Chunks.size() != 2) { return false; }
    // Require exactly one descriptor of each kind. FindChunk alone would
    // allow the order of duplicate descriptors to choose the effective data.
    const FAssetChunkData* Meta = nullptr;
    const FAssetChunkData* Blob = nullptr;
    for (const auto& Desc : Header.Chunks)
    {
        if (Desc.LevelIndex) { return false; }
        const auto* Chunk = Object.FindChunk(Desc.Kind);
        if (!Chunk || Chunk->Bytes.size() != Desc.UncompressedSize) { return false; }
        if (Desc.Kind == EAssetChunkKind::Metadata) { Meta = Chunk; }
        if (Desc.Kind == EAssetChunkKind::DataBlob) { Blob = Chunk; }
    }
    FDataAssetMeta Data;
    if (!Meta || !Blob || !DeserializeDataAssetMeta(Meta->Bytes, Data) || Data.Reserved
        || Data.Encoding != EAssetDataEncoding::Raw || Data.PayloadBytes != Blob->Bytes.size()
        || Data.ReflectedTypeName != Header.TypeTag || Meta->Bytes.size() != 12u + Data.ReflectedTypeName.size())
    {
        return false;
    }
    FSceneAsset Scene;
    std::vector<FAssetGuid> Dependencies;
    if (!DeserializeSceneAsset(Blob->Bytes, Scene) || Scene.Guid != Header.Guid
        || !CollectSceneAssetDependencies(Scene, Dependencies) || Dependencies != Header.Dependencies) { return false; }
    Out = std::move(Scene);
    return true;
}
catch (...) { return false; }
} // namespace Maho
