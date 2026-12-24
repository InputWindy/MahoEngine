// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Pure-CPU header-only instance cluster packer for LevelInstance / PackedLevelActor.
///        O(C log C) distinct counting, automatic exact bounds computation on default-empty `Header.Bounds`.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Maho
{

[[nodiscard]] constexpr double LevelInstanceCompressionRatio(std::uint32_t PackedInstanceCount,
    std::uint32_t ClusterCount) noexcept
{
    return (ClusterCount == 0) ? 1.0 : (static_cast<double>(PackedInstanceCount) / static_cast<double>(ClusterCount));
}

namespace LevelInstancePackerDetail
{

[[nodiscard]] inline std::uint32_t CountDistinctMeshKeys(const FPackedInstanceCluster* Clusters,
    std::size_t Count)
{
    std::unordered_set<FInstanceAssetKey, FInstanceAssetKeyHasher> Seen;
    Seen.reserve(Count);
    for (std::size_t I = 0; I < Count; ++I) { Seen.insert(Clusters[I].MeshKey); }
    return static_cast<std::uint32_t>(Seen.size());
}

[[nodiscard]] inline std::uint32_t CountDistinctMaterialKeys(const FPackedInstanceCluster* Clusters,
    std::size_t Count)
{
    std::unordered_set<FInstanceAssetKey, FInstanceAssetKeyHasher> Seen;
    Seen.reserve(Count);
    for (std::size_t I = 0; I < Count; ++I) { Seen.insert(Clusters[I].MaterialKey); }
    return static_cast<std::uint32_t>(Seen.size());
}

} // namespace LevelInstancePackerDetail

[[nodiscard]] inline FLevelInstancePackStats EvaluateLevelInstancePackStats(
    const FLevelInstanceDesc& Desc)
{
    FLevelInstancePackStats Stats{};
    Stats.SourceInstanceCount = Desc.SourceInstanceCount;
    Stats.ClusterCount        = static_cast<std::uint32_t>(Desc.Clusters.size());
    for (const FPackedInstanceCluster& Cluster : Desc.Clusters)
    {
        Stats.PackedInstanceCount += Cluster.InstanceCount();
    }
    Stats.DistinctMeshCount     = LevelInstancePackerDetail::CountDistinctMeshKeys(Desc.Clusters.data(), Desc.Clusters.size());
    Stats.DistinctMaterialCount = LevelInstancePackerDetail::CountDistinctMaterialKeys(Desc.Clusters.data(), Desc.Clusters.size());
    Stats.DroppedInstanceCount  = (Desc.SourceInstanceCount > Stats.PackedInstanceCount)
        ? (Desc.SourceInstanceCount - Stats.PackedInstanceCount) : 0u;
    Stats.CompressionRatio      = LevelInstanceCompressionRatio(Stats.PackedInstanceCount, Stats.ClusterCount);
    return Stats;
}

[[nodiscard]] inline bool PackLevelInstanceClusters(const FLevelInstanceDesc& Header,
    std::span<const FLevelInstancePlacement> Placements, FLevelInstanceDesc& Out,
    FLevelInstancePackStats* OutStats = nullptr)
{
    FLevelInstancePackStats Stats{};
    Stats.SourceInstanceCount = static_cast<std::uint32_t>(Placements.size());

    if (!Header.InstanceGuid.IsValid())
    {
        if (OutStats != nullptr) { *OutStats = Stats; }
        return false;
    }

    std::vector<const FLevelInstancePlacement*> Sorted;
    Sorted.reserve(Placements.size());
    for (const FLevelInstancePlacement& P : Placements)
    {
        const bool bFinite = P.Translation.IsFinite() && P.RotationEulerRadians.IsFinite() && P.Scale.IsFinite();
        if (!P.MeshKey.IsValid() || !bFinite)
        {
            ++Stats.DroppedInstanceCount;
            continue;
        }
        Sorted.push_back(&P);
    }

    std::sort(Sorted.begin(), Sorted.end(),
        [](const FLevelInstancePlacement* L, const FLevelInstancePlacement* R) noexcept
        {
            if (L->MeshKey != R->MeshKey)                   { return L->MeshKey < R->MeshKey; }
            if (L->MaterialKey != R->MaterialKey)           { return L->MaterialKey < R->MaterialKey; }
            if (L->Translation.X != R->Translation.X)       { return L->Translation.X < R->Translation.X; }
            if (L->Translation.Y != R->Translation.Y)       { return L->Translation.Y < R->Translation.Y; }
            if (L->Translation.Z != R->Translation.Z)       { return L->Translation.Z < R->Translation.Z; }
            return L->EntityGuid < R->EntityGuid;
        });

    if (Sorted.empty())
    {
        if (OutStats != nullptr) { *OutStats = Stats; }
        return false;
    }

    FLevelInstanceDesc Packed = Header;
    Packed.Clusters.clear();

    FBox3d Bounds = FBox3d::Empty();

    std::size_t Begin = 0;
    while (Begin < Sorted.size())
    {
        std::size_t End = Begin + 1;
        while (End < Sorted.size()
            && Sorted[End]->MeshKey == Sorted[Begin]->MeshKey
            && Sorted[End]->MaterialKey == Sorted[Begin]->MaterialKey)
        {
            ++End;
        }

        FPackedInstanceCluster Cluster;
        Cluster.MeshKey     = Sorted[Begin]->MeshKey;
        Cluster.MaterialKey = Sorted[Begin]->MaterialKey;
        Cluster.Origin      = Sorted[Begin]->Translation;
        for (std::size_t I = Begin; I < End; ++I)
        {
            const FVec3d& T = Sorted[I]->Translation;
            Cluster.Origin.X = std::min(Cluster.Origin.X, T.X);
            Cluster.Origin.Y = std::min(Cluster.Origin.Y, T.Y);
            Cluster.Origin.Z = std::min(Cluster.Origin.Z, T.Z);
        }

        const std::size_t GroupCount = End - Begin;
        Cluster.RelativeTranslations.reserve(GroupCount);
        Cluster.RelativeRotations.reserve(GroupCount);
        Cluster.RelativeScales.reserve(GroupCount);

        for (std::size_t I = Begin; I < End; ++I)
        {
            const FLevelInstancePlacement& P = *Sorted[I];
            Cluster.RelativeTranslations.push_back((P.Translation - Cluster.Origin).ToFloat());
            Cluster.RelativeRotations.push_back(P.RotationEulerRadians.ToFloat());
            Cluster.RelativeScales.push_back(P.Scale.ToFloat());
            Bounds.Encapsulate(P.Translation);
        }

        Packed.Clusters.push_back(std::move(Cluster));
        Begin = End;
    }

    Packed.SourceInstanceCount = Stats.SourceInstanceCount;
    if (!Header.Bounds.IsValid() && Bounds.IsValid())
    {
        Packed.Bounds = Bounds;
    }

    Stats.PackedInstanceCount   = Stats.SourceInstanceCount - Stats.DroppedInstanceCount;
    Stats.ClusterCount          = static_cast<std::uint32_t>(Packed.Clusters.size());
    Stats.DistinctMeshCount     = LevelInstancePackerDetail::CountDistinctMeshKeys(Packed.Clusters.data(), Packed.Clusters.size());
    Stats.DistinctMaterialCount = LevelInstancePackerDetail::CountDistinctMaterialKeys(Packed.Clusters.data(), Packed.Clusters.size());
    Stats.CompressionRatio      = LevelInstanceCompressionRatio(Stats.PackedInstanceCount, Stats.ClusterCount);

    Out = std::move(Packed);
    if (OutStats != nullptr) { *OutStats = Stats; }
    return true;
}

} // namespace Maho
