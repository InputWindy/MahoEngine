// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeField/Height.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string_view>
#include <utility>

namespace Maho::ComputeField
{
namespace
{
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
constexpr std::uint32_t StepsPerSecond = 60;
constexpr std::uint32_t RowMajorF32 = 1;
constexpr std::uint32_t RowMajorHeightVelocityF32 = 2;
constexpr float MetresPerCell = 1.f;

template<class TKey>
void WriteHeader(FAssetBinaryWriter& W, TKey Key, std::uint32_t Magic, std::uint32_t Schema,
                 std::uint32_t Layout, float Tolerance)
{
    W.WriteU32(Magic);
    W.WriteU32(Schema);
    W.WriteU32(SolverRevision);
    W.WriteU32(StepsPerSecond);
    W.WriteF32(MetresPerCell);
    W.WriteU32(Layout);
    W.WriteF32(Tolerance);
    W.WriteU32(Key.Width);
    W.WriteU32(Key.Height);
    W.WriteU32(Key.Step);
    W.WriteU64(Key.Digest);
}

void WriteKey(FAssetBinaryWriter& W, FHeightKey Key)
{
    WriteHeader(W, Key, 0x54474843, 1, RowMajorF32, SampleTolerance); // CHGT v1
}

void WriteKey(FAssetBinaryWriter& W, FCheckpointKey Key)
{
    WriteHeader(W, Key, 0x504B4843, 1, RowMajorHeightVelocityF32, 0.f); // CHKP v1
}

template<class TKey>
bool Valid(TKey Key)
{
    return Key.Digest && Key.Width && Key.Height && std::uint64_t{Key.Width} * Key.Height <= MaxCells;
}

template<class TKey>
TKey IdentifyAt(const FQuery& Query, std::uint32_t Step)
{
    const auto& Start = Query.Initial;
    if (Step < Start.Step || Step > Query.TargetStep || !IsValid(Start)) return {};
    TKey Key{Start.Width, Start.Height, Step, 0};
    std::vector<std::byte> Source;
    FAssetBinaryWriter Writer(Source);
    WriteKey(Writer, Key);
    Writer.WriteU32(Start.Step);
    Source.reserve(Source.size() + Start.Cells.size() * sizeof(FCell) + Query.Impulses.size() * sizeof(FImpulse));
    for (const auto& C : Start.Cells)
    {
        Writer.WriteF32(C.Height);
        Writer.WriteF32(C.Velocity);
    }
    for (const auto& E : Query.Impulses)
    {
        if (!IsValid(E, Start)) return {};
        if (E.Step <= Start.Step || E.Step > Key.Step) continue;
        Writer.WriteU32(E.Step);
        Writer.WriteU32(E.X);
        Writer.WriteU32(E.Y);
        Writer.WriteF32(E.Strength);
    }
    Key.Digest = ComputeAssetHash64(Source.data(), Source.size());
    return Key;
}

template<class TKey>
std::span<const std::byte> Payload(std::span<const std::byte> Bytes, TKey Requested, std::size_t Stride)
{
    if (!Valid(Requested)) return {};
    std::vector<std::byte> Prefix;
    FAssetBinaryWriter Writer(Prefix);
    WriteKey(Writer, Requested);
    const auto Size = std::size_t{Requested.Width} * Requested.Height * Stride;
    if (Bytes.size() != Prefix.size() + Size + sizeof(std::uint64_t)
        || !std::ranges::equal(Prefix, Bytes.first(Prefix.size()))) return {};
    FAssetBinaryReader Trailer(Bytes.last(8));
    std::uint64_t Hash{};
    if (!Trailer.ReadU64(Hash) || Hash != ComputeAssetHash64(Bytes.data(), Bytes.size() - 8)) return {};
    return Bytes.subspan(Prefix.size(), Size);
}

std::span<const std::byte> AssetBytes(const IAssetObject& Asset, FAssetGuid Guid, std::string_view TypeTag)
{
    const auto& H = Asset.GetHeader();
    const auto* Info = Asset.FindChunk(EAssetChunkKind::Metadata);
    const auto* Blob = Asset.FindChunk(EAssetChunkKind::DataBlob);
    if (!Guid.IsValid() || Asset.GetGuid() != Guid || H.Guid != Guid || !Info || !Blob
        || Asset.GetAssetType() != EAssetType::DataAsset || H.AssetType != EAssetType::DataAsset
        || H.SchemaVersion != 1 || H.TargetPlatform != EAssetTargetPlatform::Neutral
        || H.TypeTag != TypeTag || !H.Dependencies.empty() || H.Chunks.size() != 2)
        return {};
    const auto ValidChunk = [](const FAssetChunkDesc& Desc, const FAssetChunkData& Data)
    {
        return Desc.Kind == Data.Kind && !Desc.LevelIndex && !Data.LevelIndex
            && Desc.UncompressedSize == Data.Bytes.size()
            && Desc.ContentHash64 == ComputeAssetHash64(Data.Bytes.data(), Data.Bytes.size());
    };
    FDataAssetMeta Meta;
    if (!ValidChunk(H.Chunks[0], *Info) || !ValidChunk(H.Chunks[1], *Blob)
        || H.SourceHash64 != H.Chunks[1].ContentHash64
        || !DeserializeDataAssetMeta(Info->Bytes, Meta) || Meta.Encoding != EAssetDataEncoding::Raw
        || Meta.PayloadBytes != Blob->Bytes.size() || Meta.Reserved || Meta.ReflectedTypeName != H.TypeTag
        || Info->Bytes.size() != 12u + Meta.ReflectedTypeName.size()) return {};
    return Blob->Bytes;
}
}

FHeightKey Identify(const FQuery& Query)
{
    return IdentifyAt<FHeightKey>(Query, Query.TargetStep);
}

FCheckpointKey IdentifyCheckpoint(const FQuery& Query, std::uint32_t Step)
{
    return IdentifyAt<FCheckpointKey>(Query, Step);
}

bool Matches(const FSnapshot& Snapshot, FHeightKey Key) noexcept
{
    return Snapshot && Valid(Key) && Snapshot->Key == Key
        && Snapshot->Samples.size() == std::uint64_t{Key.Width} * Key.Height
        && std::ranges::all_of(Snapshot->Samples, [](float V) { return std::isfinite(V); });
}

std::uint64_t SampleRevision(const FSnapshot& Snapshot) noexcept
{
    if (!Snapshot || !Matches(Snapshot, Snapshot->Key)) return 0;
    const auto& Key = Snapshot->Key;
    const std::array<std::uint64_t, 4> Stamp{Key.Digest, Key.Step,
        (std::uint64_t{Key.Width} << 32u) | Key.Height,
        ComputeAssetHash64(Snapshot->Samples.data(), Snapshot->Samples.size() * sizeof(float))};
    const auto Value = ComputeAssetHash64(Stamp.data(), sizeof(Stamp));
    return Value ? Value : 1;
}

bool Encode(const FSnapshot& Snapshot, FHeightKey Requested, std::vector<std::byte>& Out)
{
    if (!Matches(Snapshot, Requested)) return false;
    std::vector<std::byte> Bytes;
    FAssetBinaryWriter Writer(Bytes);
    WriteKey(Writer, Requested);
    Bytes.reserve(Bytes.size() + Snapshot->Samples.size() * sizeof(float) + sizeof(std::uint64_t));
    for (const float V : Snapshot->Samples) Writer.WriteF32(V);
    Writer.WriteU64(ComputeAssetHash64(Bytes.data(), Bytes.size()));
    Out = std::move(Bytes);
    return true;
}

bool Decode(std::span<const std::byte> Bytes, FHeightKey Requested, EDemand Demand, FSnapshot& Out)
{
    if (Demand != EDemand::Sample) return false;
    const auto Data = Payload(Bytes, Requested, sizeof(float));
    if (Data.empty()) return false;
    auto Next = std::make_shared<FHeight>();
    Next->Key = Requested;
    Next->Samples.resize(Data.size() / sizeof(float));
    FAssetBinaryReader Reader(Data);
    for (float& V : Next->Samples)
        if (!Reader.ReadF32(V) || !std::isfinite(V)) return false;
    Out = std::move(Next);
    return true;
}

bool Decode(const IAssetObject& Asset, FAssetGuid Guid, FHeightKey Requested, EDemand Demand, FSnapshot& Out)
{
    return Decode(AssetBytes(Asset, Guid, "ComputeField.Height"), Requested, Demand, Out);
}

bool Matches(const FCheckpoint& Checkpoint, FCheckpointKey Key) noexcept
{
    const auto& State = Checkpoint.State;
    return State && Valid(Key) && Checkpoint.Key == Key && State->Width == Key.Width
        && State->Height == Key.Height && State->Step == Key.Step && IsValid(*State);
}

bool EncodeCheckpoint(const FCheckpoint& Checkpoint, FCheckpointKey Requested, std::vector<std::byte>& Out)
{
    if (!Matches(Checkpoint, Requested)) return false;
    std::vector<std::byte> Bytes;
    FAssetBinaryWriter Writer(Bytes);
    WriteKey(Writer, Requested);
    Bytes.reserve(Bytes.size() + Checkpoint.State->Cells.size() * sizeof(FCell) + sizeof(std::uint64_t));
    for (const auto& C : Checkpoint.State->Cells)
    {
        Writer.WriteF32(C.Height);
        Writer.WriteF32(C.Velocity);
    }
    Writer.WriteU64(ComputeAssetHash64(Bytes.data(), Bytes.size()));
    Out = std::move(Bytes);
    return true;
}

bool DecodeCheckpoint(std::span<const std::byte> Bytes, FCheckpointKey Requested, FCheckpoint& Out)
{
    const auto Data = Payload(Bytes, Requested, sizeof(FCell));
    if (Data.empty()) return false;
    auto State = std::make_shared<FField>(MakeField(Requested.Width, Requested.Height));
    State->Step = Requested.Step;
    FAssetBinaryReader Reader(Data);
    for (auto& C : State->Cells)
        if (!Reader.ReadF32(C.Height) || !Reader.ReadF32(C.Velocity)
            || !std::isfinite(C.Height) || !std::isfinite(C.Velocity)) return false;
    Out = {Requested, std::move(State)};
    return true;
}

bool DecodeCheckpoint(const IAssetObject& Asset, FAssetGuid Guid, FCheckpointKey Requested, FCheckpoint& Out)
{
    return DecodeCheckpoint(AssetBytes(Asset, Guid, "ComputeField.Checkpoint"), Requested, Out);
}
}
