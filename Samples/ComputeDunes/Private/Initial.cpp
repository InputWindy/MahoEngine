// Copyright (c) 2026 Maho Engine contributors.
#include "Initial.h"
#include <algorithm>
#include <limits>
#include <utility>

namespace Maho::ComputeDunes
{
namespace
{
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

std::vector<std::byte> Header(FRecipe Recipe)
{
    std::vector<std::byte> Bytes;
    FAssetBinaryWriter W(Bytes);
    W.WriteU32(0x454E5544); // DUNE, little endian
    W.WriteU32(1); // schema
    W.WriteU32(1); // generation algorithm
    W.WriteU32(Side);
    W.WriteU64(0); // step
    W.WriteF32(1.f); // metres per cell
    W.WriteU32(1); // row-major binary32 height and wetness
    W.WriteU32(Recipe.Crest);
    W.WriteU32(Recipe.WetPercent);
    return Bytes;
}

bool Matches(const FAssetChunkDesc& Desc, const FAssetChunkData& Data, EAssetChunkKind Kind)
{
    return Desc.Kind == Kind && Data.Kind == Kind && !Desc.LevelIndex && !Data.LevelIndex
        && !Desc.Reserved && !Desc.Flags && Desc.Compression == EAssetCompressionType::None
        && Desc.UncompressedSize == Data.Bytes.size() && Desc.CompressedSize == Data.Bytes.size()
        && Desc.ContentHash64 == ComputeAssetHash64(Data.Bytes.data(), Data.Bytes.size());
}
}

Compute::FRevision Identify(FRecipe Recipe)
{
    if (!Valid(Recipe)) return 0;
    const auto Bytes = Header(Recipe);
    return ComputeAssetHash64(Bytes.data(), Bytes.size());
}

bool Encode(FRecipe Recipe, const FInitial& Sample, std::vector<std::byte>& Out)
{
    if (!Sample.Value || !Sample.Version || Sample.Version != Identify(Recipe)
        || Sample.Step || Sample.Value->Step || !Valid(*Sample.Value)) return false;
    auto Bytes = Header(Recipe);
    Bytes.reserve(InitialBytes);
    FAssetBinaryWriter W(Bytes);
    W.WriteU64(Sample.Version);
    for (const auto& C : Sample.Value->Cells)
    {
        W.WriteF32(C.Height);
        W.WriteF32(C.Wetness);
    }
    W.WriteU64(ComputeAssetHash64(Bytes.data(), Bytes.size()));
    Out = std::move(Bytes);
    return true;
}

FInitial Decode(FRecipe Recipe, std::span<const std::byte> Bytes)
{
    const auto Version = Identify(Recipe);
    if (!Version || Bytes.size() != InitialBytes) return {};
    auto Expected = Header(Recipe);
    FAssetBinaryWriter W(Expected);
    W.WriteU64(Version);
    if (!std::ranges::equal(Expected, Bytes.first(Expected.size()))) return {};
    FAssetBinaryReader Trailer(Bytes.last(8));
    std::uint64_t Check{};
    if (!Trailer.ReadU64(Check) || Check != ComputeAssetHash64(Bytes.data(), Bytes.size() - 8)) return {};
    FAssetBinaryReader Reader(Bytes.subspan(Expected.size(), Side * Side * 8u));
    auto Initial = std::make_shared<FField>();
    for (auto& C : Initial->Cells)
        if (!Reader.ReadF32(C.Height) || !Reader.ReadF32(C.Wetness)) return {};
    if (!Valid(*Initial)) return {};
    return {std::move(Initial), Version, 0};
}

FInitial Decode(FRecipe Recipe, FAssetGuid Guid, const IAssetObject& Object)
{
    const auto& H = Object.GetHeader();
    const auto* Meta = Object.FindChunk(EAssetChunkKind::Metadata);
    const auto* Data = Object.FindChunk(EAssetChunkKind::DataBlob);
    if (!Guid.IsValid() || H.Guid != Guid || Object.GetGuid() != Guid || H.TypeTag != TypeTag
        || H.AssetType != EAssetType::DataAsset || Object.GetAssetType() != EAssetType::DataAsset
        || H.TargetPlatform != EAssetTargetPlatform::Neutral || H.SchemaVersion != 1 || H.Flags
        || !H.Dependencies.empty() || H.Chunks.size() != 2 || !Meta || !Data
        || Meta->Bytes.size() != 12u + TypeTag.size() || Data->Bytes.size() != InitialBytes
        || H.SourceHash64 != H.Chunks[1].ContentHash64
        || !Matches(H.Chunks[0], *Meta, EAssetChunkKind::Metadata)
        || !Matches(H.Chunks[1], *Data, EAssetChunkKind::DataBlob)) return {};
    FDataAssetMeta Info;
    if (!DeserializeDataAssetMeta(Meta->Bytes, Info) || Info.Encoding != EAssetDataEncoding::Raw
        || Info.ReflectedTypeName != TypeTag || Info.Reserved || Info.PayloadBytes != InitialBytes)
        return {};
    return Decode(Recipe, Data->Bytes);
}
}
