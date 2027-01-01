// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeFunction/Charge.h>
#include <Asset/AssetFormat.h>

namespace Maho::Charge
{
namespace
{
using FBytes = std::vector<std::byte>;

FBytes Prefix(const FKey& Key)
{
    FBytes Data;
    FAssetBinaryWriter W(Data);
    W.WriteU32(0x31474843); // CHG1, complete charge column in ascending index order
    W.WriteU32(1);          // Initialization rule, units, step and precision revision
    W.WriteU64(Key.Program);
    W.WriteU32(Key.Recipe.First);
    W.WriteU32(Key.Recipe.Count);
    W.WriteU32(Key.Recipe.Step);
    W.WriteI32(Key.Recipe.Step ? Key.Recipe.Feed : 0);
    return Data;
}

bool Valid(float X) { return X >= 0.f && X <= 1.f; }
}

Compute::FRevision FKey::Version() const
{
    auto Value = InitialVersion();
    for (std::uint32_t I = 1; Value && I <= Recipe.Step; ++I)
        Value = Extend(Program, Value, I, Recipe.Feed);
    return Value;
}

Compute::FRevision FKey::InitialVersion() const
{
    if (!Program || !Recipe.Valid()) return 0;
    auto Seed = *this;
    Seed.Recipe.Step = 0;
    Seed.Recipe.Feed = 0;
    const auto Bytes = Prefix(Seed);
    return ComputeAssetHash64(Bytes.data(), Bytes.size());
}

Compute::FRevision FKey::Extend(Compute::FRevision Program, Compute::FRevision Previous,
                               std::uint64_t Step, std::int32_t Feed)
{
    if (!Program || !Previous || !Step || Feed < -256 || Feed > 256) return 0;
    FBytes Bytes;
    FAssetBinaryWriter W(Bytes);
    W.WriteU64(Program);
    W.WriteU64(Previous);
    W.WriteU64(Step);
    W.WriteI32(Feed);
    return ComputeAssetHash64(Bytes.data(), Bytes.size());
}

bool FKey::Encode(const FCheckpoint& Sample, FBytes& Bytes) const
{
    if (!Sample.Value || !Sample.Version || Sample.Version != Version() || Sample.Step != Recipe.Step
        || Sample.Value->size() != Recipe.Count) return false;
    auto Data = Prefix(*this);
    FAssetBinaryWriter Writer(Data);
    for (const auto& Value : *Sample.Value)
    {
        if (Value.Width != 1 || !Valid(Value.Data[0])) return false;
        Writer.WriteF32(Value.Data[0]);
    }
    Writer.WriteU64(ComputeAssetHash64(Data.data(), Data.size()));
    Bytes = std::move(Data);
    return true;
}

FCheckpoint FKey::Decode(std::span<const std::byte> Bytes) const
{
    const auto Key = Version();
    const auto Header = Prefix(*this);
    if (!Key || Bytes.size() != Header.size() + 4u * Recipe.Count + 8
        || !std::ranges::equal(Header, Bytes.first(Header.size()))) return {};
    std::uint64_t Hash{};
    if (!FAssetBinaryReader(Bytes.last(8)).ReadU64(Hash)
        || Hash != ComputeAssetHash64(Bytes.data(), Bytes.size() - 8)) return {};
    auto State = std::make_shared<FState>();
    State->reserve(Recipe.Count);
    FAssetBinaryReader Reader(Bytes.subspan(Header.size(), 4u * Recipe.Count));
    for (std::uint32_t I = 0; I < Recipe.Count; ++I)
    {
        float Value{};
        if (!Reader.ReadF32(Value) || !Valid(Value)) return {};
        State->emplace_back(Value);
    }
    return {std::move(State), Key, Recipe.Step};
}

FCheckpoint FKey::Decode(const IAssetObject& Object, FAssetGuid Guid) const
{
    const auto& H = Object.GetHeader();
    const auto* Blob = Object.FindChunk(EAssetChunkKind::DataBlob);
    const auto* Meta = Object.FindChunk(EAssetChunkKind::Metadata);
    if (!Guid.IsValid() || Object.GetGuid() != Guid || H.Guid != Guid || !Blob || !Meta
        || Object.GetAssetType() != EAssetType::DataAsset || H.AssetType != EAssetType::DataAsset
        || H.TypeTag != TypeTag || H.TargetPlatform != EAssetTargetPlatform::Neutral
        || H.SchemaVersion != 1 || H.Flags || H.Chunks.size() != 2 || !H.Dependencies.empty()
        || Blob->Bytes.size() > MaxBytes) return {};
    FBytes Expected;
    SerializeDataAssetMeta({EAssetDataEncoding::Raw, 0, static_cast<std::uint32_t>(Blob->Bytes.size()), H.TypeTag}, Expected);
    const auto ValidChunk = [](const FAssetChunkDesc& Desc, const FAssetChunkData& Data)
    {
        return Desc.Kind == Data.Kind && !Desc.LevelIndex && !Data.LevelIndex
            && Desc.UncompressedSize == Data.Bytes.size()
            && Desc.ContentHash64 == ComputeAssetHash64(Data.Bytes.data(), Data.Bytes.size());
    };
    if (Meta->Bytes != Expected || !ValidChunk(H.Chunks[0], *Meta) || !ValidChunk(H.Chunks[1], *Blob)
        || H.SourceHash64 != H.Chunks[1].ContentHash64) return {};
    return Decode(Blob->Bytes);
}
}
