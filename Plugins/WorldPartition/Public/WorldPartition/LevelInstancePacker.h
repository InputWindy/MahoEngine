// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Pure-CPU header-only instance cluster packer for LevelInstance / PackedLevelActor
///        (works identically for 3D static meshes, 2.5D props, and 2D macro-tile batches).
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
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
    std::size_t Count) noexcept
{
    std::uint32_t Distinct = 0;
    for (std::size_t I = 0; I < Count; ++I)
    {
        bool bSeen = false;
        for (std::size_t P = 0; P < I; ++P)
        {
            if (Clusters[P].MeshKey == Clusters[I].MeshKey) { bSeen = true; break; }
        }
        if (!bSeen) { ++Distinct; }
    }
    return Distinct;
}

[[nodiscard]] inline std::uint32_t CountDistinctMaterialKeys(const FPackedInstanceCluster* Clusters,
    std::size_t Count) noexcept
{
    std::uint32_t Distinct = 0;
    for (std::size_t I = 0; I < Count; ++I)
    {
        bool bSeen = false;
        for (std::size_t P = 0; P < I; ++P)
        {
            if (Clusters[P].MaterialKey == Clusters[I].MaterialKey) { bSeen = true; break; }
        }
        if (!bSeen) { ++Distinct; }
    }
    return Distinct;
}

} // namespace LevelInstancePackerDetail

[[nodiscard]] inline FLevelInstancePackStats EvaluateLevelInstancePackStats(
    const FLevelInstanceDesc& Desc) noexcept
{
    FLevelInstancePackStats Stats;
    Stats.SourceInstanceCount = Desc.SourceInstanceCount;
    Stats.ClusterCount        = static_cast<std::uint32_t>(Desc.Clusters.size());
    for (const FPackedInstanceCluster& Cluster : Desc.Clusters)
    {
        Stats.PackedInstanceCount += Cluster.InstanceCount();
    }
    Stats.DistinctMeshCount = LevelInstancePackerDetail::CountDistinctMeshKeys(
        Desc.Clusters.data(), Desc.Clusters.size());
    Stats.DistinctMaterialCount = LevelInstancePackerDetail::CountDistinctMaterialKeys(
        Desc.Clusters.data(), Desc.Clusters.size());
    Stats.DroppedInstanceCount = (Desc.SourceInstanceCount > Stats.PackedInstanceCount)
        ? (Desc.SourceInstanceCount - Stats.PackedInstanceCount) : 0u;
    Stats.CompressionRatio = LevelInstanceCompressionRatio(Stats.PackedInstanceCount, Stats.ClusterCount);
    return Stats;
}

[[nodiscard]] inline bool PackLevelInstanceClusters(const FLevelInstanceDesc& Header,
    std::span<const FLevelInstancePlacement> Placements, FLevelInstanceDesc& Out,
    FLevelInstancePackStats* OutStats = nullptr)
{
    FLevelInstancePackStats Stats;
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
            if (L->RotationEulerRadians.X != R->RotationEulerRadians.X) { return L->RotationEulerRadians.X < R->RotationEulerRadians.X; }
            if (L->RotationEulerRadians.Y != R->RotationEulerRadians.Y) { return L->RotationEulerRadians.Y < R->RotationEulerRadians.Y; }
            if (L->RotationEulerRadians.Z != R->RotationEulerRadians.Z) { return L->RotationEulerRadians.Z < R->RotationEulerRadians.Z; }
            if (L->Scale.X != R->Scale.X)                   { return L->Scale.X < R->Scale.X; }
            if (L->Scale.Y != R->Scale.Y)                   { return L->Scale.Y < R->Scale.Y; }
            if (L->Scale.Z != R->Scale.Z)                   { return L->Scale.Z < R->Scale.Z; }
            return L->EntityGuid < R->EntityGuid;
        });

    if (Sorted.empty())
    {
        if (OutStats != nullptr) { *OutStats = Stats; }
        return false;
    }

    FLevelInstanceDesc Packed = Header;
    Packed.Clusters.clear();

    FBox3d Bounds{};
    bool   bHasBounds = false;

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

            const FBox3d PointBox{ P.Translation, P.Translation };
            if (!bHasBounds) { Bounds = PointBox; bHasBounds = true; }
            else             { Bounds.Encapsulate(PointBox); }
        }

        Packed.Clusters.push_back(std::move(Cluster));
        Begin = End;
    }

    Packed.SourceInstanceCount = Stats.SourceInstanceCount;
    if (!Header.Bounds.IsValid() && bHasBounds)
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
