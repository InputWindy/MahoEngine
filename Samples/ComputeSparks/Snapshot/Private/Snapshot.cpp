// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeSparks/Snapshot.h>

#include <algorithm>
#include <cmath>

namespace Maho::ComputeSparks
{
namespace
{
using FBytes = std::vector<std::byte>;
using FWriter = FAssetBinaryWriter;

void Write(FWriter& W, FVector V) { W.WriteF32(V.X); W.WriteF32(V.Y); W.WriteF32(V.Z); }
void Write(FWriter& W, FLight V) { W.WriteF32(V.R); W.WriteF32(V.G); W.WriteF32(V.B); W.WriteF32(V.A); }
bool Finite(FVector V) { return std::isfinite(V.X) && std::isfinite(V.Y) && std::isfinite(V.Z); }
bool Valid(FLight V)
{
    return Finite({V.R, V.G, V.B}) && V.R >= 0 && V.G >= 0 && V.B >= 0 && V.A >= 0 && V.A <= 1;
}

void Format(FWriter& W)
{
    W.WriteU32(0x31574b53); // SKW1, little endian binary32 centres, velocities, lights
    W.WriteU32(KernelRevision);
    W.WriteF32(1.f); // metres per world unit, velocity per second
}

bool Prefix(const FSnapshotKey& Key, FBytes& Out)
{
    if (!Key.Version || Key.Capacity > MaxRows || !Key.Rays || Key.Rays > Key.Capacity
        || Key.Bursts.size() > Key.Capacity / Key.Rays) return false;
    FWriter W(Out);
    Format(W);
    W.WriteU64(Key.Step); W.WriteU64(Key.Version);
    W.WriteU32(Key.Capacity); W.WriteU32(Key.Rays);
    W.WriteU32(static_cast<std::uint32_t>(Key.Bursts.size()));
    for (std::size_t I = 0; I < Key.Bursts.size(); ++I)
    {
        const auto& Event = Key.Bursts[I];
        if (Event.first > Key.Step || (I && Key.Bursts[I-1] >= Event)) return false;
        W.WriteU64(Event.first); W.WriteU64(Event.second);
    }
    return true;
}

FIdentity Identity(const FSnapshotKey& Key, std::size_t I)
{
    const auto [Birth, Sequence] = Key.Bursts[I / Key.Rays];
    return {Birth, Sequence, static_cast<std::uint32_t>(I % Key.Rays), 1};
}
}

FSnapshotKey Identify(const FRecipe& R, const FWindow& Window)
{
    ComputeParticles::TEventHistory<FSource> Active;
    if (!CollectSources(R, Window, Active)) return {};
    FSnapshotKey Key{Window.Now, 0, R.Capacity, R.RaysPerSource, {}};
    FBytes Bytes;
    FWriter W(Bytes);
    Format(W);
    W.WriteU64(Window.Now);
    W.WriteU32(R.Frequency); W.WriteU32(R.Steps); W.WriteU32(R.SourcesPerStep);
    W.WriteU32(R.RaysPerSource); W.WriteU32(R.Capacity);
    W.WriteF32(R.LowSpeed); W.WriteF32(R.HighSpeed); W.WriteF32(R.ApertureDegrees);
    Write(W, R.Acceleration);
    W.WriteU32(static_cast<std::uint32_t>(R.Ramp.size()));
    for (const auto& Knot : R.Ramp) { W.WriteF32(Knot.Fraction); Write(W, Knot.Light); }
    for (const auto& E : Active.Events())
    {
        Key.Bursts.emplace_back(E.Step, E.Sequence);
        W.WriteU64(E.Step); W.WriteU64(E.Sequence); W.WriteU64(E.Seed);
        Write(W, E.Center); Write(W, E.Axis); W.WriteF32(E.Radiance);
    }
    Key.Version = ComputeAssetHash64(Bytes.data(), Bytes.size());
    return Key;
}

bool Encode(const FSnapshotKey& Key, const FRowSample& Completed, FBytes& Bytes)
{
    FBytes Next;
    if (!Completed.Value || Completed.Version != Key.Version || Completed.Step != Key.Step
        || !Prefix(Key, Next)) return false;
    const auto& Rows = *Completed.Value;
    if (Rows.Capacity() != Key.Capacity || Rows.Size() != Key.Bursts.size() * Key.Rays) return false;
    Next.reserve(Next.size() + Rows.Size() * 40 + 8);
    FWriter W(Next);
    for (std::size_t I = 0; I < Rows.Size(); ++I)
    {
        const auto [P, V, L] = Rows.Read(I);
        if (Rows.Keys()[I] != Identity(Key, I) || !Finite(P) || !Finite(V) || !Valid(L)) return false;
        Write(W, P); Write(W, V); Write(W, L);
    }
    W.WriteU64(ComputeAssetHash64(Next.data(), Next.size()));
    Bytes = std::move(Next);
    return true;
}

bool Decode(std::span<const std::byte> Bytes, const FSnapshotKey& Key, EDemand Demand, FRowSample& Out)
{
    FBytes Header;
    if (Demand != EDemand::Sample || !Prefix(Key, Header)) return false;
    const auto Count = Key.Bursts.size() * Key.Rays;
    if (Bytes.size() != Header.size() + Count * 40 + 8
        || !std::ranges::equal(Header, Bytes.first(Header.size()))) return false;
    std::uint64_t Hash{};
    FAssetBinaryReader Footer(Bytes.last(8));
    if (!Footer.ReadU64(Hash) || Hash != ComputeAssetHash64(Bytes.data(), Bytes.size() - 8)) return false;
    FAssetBinaryReader R(Bytes.subspan(Header.size(), Count * 40));
    auto Rows = std::make_shared<FDataSet>(Key.Capacity);
    if (!Rows->Reserve(Count)) return false;
    for (std::size_t I = 0; I < Count; ++I)
    {
        FVector P, V;
        FLight L;
        if (!R.ReadF32(P.X) || !R.ReadF32(P.Y) || !R.ReadF32(P.Z) || !Finite(P)
            || !R.ReadF32(V.X) || !R.ReadF32(V.Y) || !R.ReadF32(V.Z) || !Finite(V)
            || !R.ReadF32(L.R) || !R.ReadF32(L.G) || !R.ReadF32(L.B) || !R.ReadF32(L.A) || !Valid(L)
            || !Rows->Append(Identity(Key, I), {P, V, L})) return false;
    }
    Out = {std::move(Rows), Key.Version, Key.Step};
    return true;
}

bool Decode(const IAssetObject& Asset, FAssetGuid Guid, const FSnapshotKey& Key, EDemand Demand, FRowSample& Out)
{
    const auto& H = Asset.GetHeader();
    const auto* Meta = Asset.FindChunk(EAssetChunkKind::Metadata);
    const auto* Blob = Asset.FindChunk(EAssetChunkKind::DataBlob);
    if (!Guid.IsValid() || H.Guid != Guid || Asset.GetGuid() != Guid || !Meta || !Blob
        || Asset.GetAssetType() != EAssetType::DataAsset || H.AssetType != EAssetType::DataAsset
        || H.TypeTag != SnapshotType || H.SchemaVersion != 1 || H.TargetPlatform != EAssetTargetPlatform::Neutral
        || !H.Dependencies.empty() || H.Chunks.size() != 2 || Blob->Bytes.size() > SnapshotLimit) return false;
    const auto ValidChunk = [](const FAssetChunkDesc& Desc, const FAssetChunkData& Data)
    {
        return Desc.Kind == Data.Kind && !Desc.LevelIndex && !Data.LevelIndex
            && Desc.UncompressedSize == Data.Bytes.size()
            && Desc.ContentHash64 == ComputeAssetHash64(Data.Bytes.data(), Data.Bytes.size());
    };
    FBytes Expected;
    SerializeDataAssetMeta({EAssetDataEncoding::Raw, 0, static_cast<std::uint32_t>(Blob->Bytes.size()), H.TypeTag}, Expected);
    return Meta->Bytes == Expected && ValidChunk(H.Chunks[0], *Meta) && ValidChunk(H.Chunks[1], *Blob)
        && H.SourceHash64 == H.Chunks[1].ContentHash64 && Decode(Blob->Bytes, Key, Demand, Out);
}
}
