// Copyright (c) 2026 Maho Engine contributors.
#include "SpatialHash.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace Maho::WorldPartitionDetail
{
namespace
{

inline constexpr double KUnboundedExtent   = 1e12;
inline constexpr std::int64_t KMaxBucketsPerCell = 64;

[[nodiscard]] std::int64_t QuantizeAxis(double Val, double Origin, double Size) noexcept
{
    if (!std::isfinite(Val) || !std::isfinite(Origin) || !(Size > 0.0))
    {
        return 0;
    }
    const double Q = std::floor((Val - Origin) / Size);
    if (!std::isfinite(Q)) { return 0; }
    return static_cast<std::int64_t>(Q);
}

} // namespace

void CSpatialHash::Reset()
{
    Grids.clear();
    Cells.clear();
    Buckets.clear();
    LargeCells.clear();
}

void CSpatialHash::ClearCells()
{
    Cells.clear();
    Buckets.clear();
    LargeCells.clear();
}

bool CSpatialHash::AddGrid(const FGridDesc& Desc)
{
    if (Desc.Name.empty()
        || !std::isfinite(Desc.CellSize) || !(Desc.CellSize > 0.0)
        || !std::isfinite(Desc.CellSizeZ) || Desc.CellSizeZ < 0.0
        || !std::isfinite(Desc.LoadingRange) || !(Desc.LoadingRange > 0.0)
        || !std::isfinite(Desc.UnloadHysteresisRatio) || Desc.UnloadHysteresisRatio < 0.0
        || !std::isfinite(Desc.OriginX) || !std::isfinite(Desc.OriginY) || !std::isfinite(Desc.OriginZ)
        || Desc.LevelCount < 1 || Desc.LevelCount > 32)
    {
        return false;
    }
    if (FindGridIndex(Desc.Name) >= 0)
    {
        return false;
    }
    Grids.push_back(Desc);
    return true;
}

std::int32_t CSpatialHash::FindGridIndex(std::string_view Name) const noexcept
{
    for (std::size_t I = 0; I < Grids.size(); ++I)
    {
        if (Grids[I].Name == Name) { return static_cast<std::int32_t>(I); }
    }
    return -1;
}

FCellKey CSpatialHash::Quantize(std::uint32_t GridIndex, std::int32_t Level, const FVec3d& Position) const noexcept
{
    FCellKey Key{};
    Key.GridIndex = GridIndex;
    Key.Level     = Level;
    if (GridIndex >= Grids.size()) { return Key; }

    const FGridDesc& G     = Grids[GridIndex];
    const double     Size  = GridCellSizeAtLevel(G, Level);
    const double     SizeZ = GridCellSizeZAtLevel(G, Level);

    switch (G.AxisPlane)
    {
    case EPartitionAxisPlaneType::X_Strip:
        Key.CoordX = QuantizeAxis(Position.X, G.OriginX, Size);
        break;
    case EPartitionAxisPlaneType::XY_2D:
    case EPartitionAxisPlaneType::XY_Horizontal:
        Key.CoordX = QuantizeAxis(Position.X, G.OriginX, Size);
        Key.CoordY = QuantizeAxis(Position.Y, G.OriginY, Size);
        break;
    case EPartitionAxisPlaneType::XZ_Horizontal:
        Key.CoordX = QuantizeAxis(Position.X, G.OriginX, Size);
        Key.CoordY = QuantizeAxis(Position.Z, G.OriginZ, Size);
        break;
    case EPartitionAxisPlaneType::XY_Floor:
        Key.CoordX = QuantizeAxis(Position.X, G.OriginX, Size);
        Key.CoordY = QuantizeAxis(Position.Y, G.OriginY, Size);
        Key.CoordZ = QuantizeAxis(Position.Z, G.OriginZ, SizeZ);
        break;
    case EPartitionAxisPlaneType::XYZ_Volume:
        Key.CoordX = QuantizeAxis(Position.X, G.OriginX, Size);
        Key.CoordY = QuantizeAxis(Position.Y, G.OriginY, Size);
        Key.CoordZ = QuantizeAxis(Position.Z, G.OriginZ, SizeZ);
        break;
    }
    return Key;
}

FBox3d CSpatialHash::CellBoundsOf(const FCellKey& Key) const noexcept
{
    if (Key.GridIndex >= Grids.size()) { return FBox3d::Empty(); }
    const FGridDesc& G     = Grids[Key.GridIndex];
    const double     Size  = GridCellSizeAtLevel(G, Key.Level);
    const double     SizeZ = GridCellSizeZAtLevel(G, Key.Level);

    switch (G.AxisPlane)
    {
    case EPartitionAxisPlaneType::X_Strip:
    {
        const double X0 = G.OriginX + static_cast<double>(Key.CoordX) * Size;
        return FBox3d{ { X0, -KUnboundedExtent, -KUnboundedExtent }, { X0 + Size, KUnboundedExtent, KUnboundedExtent } };
    }
    case EPartitionAxisPlaneType::XY_2D:
    case EPartitionAxisPlaneType::XY_Horizontal:
    {
        const double X0 = G.OriginX + static_cast<double>(Key.CoordX) * Size;
        const double Y0 = G.OriginY + static_cast<double>(Key.CoordY) * Size;
        return FBox3d{ { X0, Y0, -KUnboundedExtent }, { X0 + Size, Y0 + Size, KUnboundedExtent } };
    }
    case EPartitionAxisPlaneType::XZ_Horizontal:
    {
        const double X0 = G.OriginX + static_cast<double>(Key.CoordX) * Size;
        const double Z0 = G.OriginZ + static_cast<double>(Key.CoordY) * Size;
        return FBox3d{ { X0, -KUnboundedExtent, Z0 }, { X0 + Size, KUnboundedExtent, Z0 + Size } };
    }
    case EPartitionAxisPlaneType::XY_Floor:
    case EPartitionAxisPlaneType::XYZ_Volume:
    {
        const double X0 = G.OriginX + static_cast<double>(Key.CoordX) * Size;
        const double Y0 = G.OriginY + static_cast<double>(Key.CoordY) * Size;
        const double Z0 = G.OriginZ + static_cast<double>(Key.CoordZ) * SizeZ;
        return FBox3d{ { X0, Y0, Z0 }, { X0 + Size, Y0 + Size, Z0 + SizeZ } };
    }
    }
    return FBox3d::Empty();
}

CSpatialHash::FCoordRange CSpatialHash::ComputeBucketRange(const FGridDesc& G, std::int32_t Level,
    const FBox3d& Region) const noexcept
{
    const double Size  = GridCellSizeAtLevel(G, Level);
    const double SizeZ = GridCellSizeZAtLevel(G, Level);
    FCoordRange R{};

    switch (G.AxisPlane)
    {
    case EPartitionAxisPlaneType::X_Strip:
        R.MinX = QuantizeAxis(Region.Min.X, G.OriginX, Size);
        R.MaxX = QuantizeAxis(Region.Max.X, G.OriginX, Size);
        break;
    case EPartitionAxisPlaneType::XY_2D:
    case EPartitionAxisPlaneType::XY_Horizontal:
        R.MinX = QuantizeAxis(Region.Min.X, G.OriginX, Size);
        R.MaxX = QuantizeAxis(Region.Max.X, G.OriginX, Size);
        R.MinY = QuantizeAxis(Region.Min.Y, G.OriginY, Size);
        R.MaxY = QuantizeAxis(Region.Max.Y, G.OriginY, Size);
        break;
    case EPartitionAxisPlaneType::XZ_Horizontal:
        R.MinX = QuantizeAxis(Region.Min.X, G.OriginX, Size);
        R.MaxX = QuantizeAxis(Region.Max.X, G.OriginX, Size);
        R.MinY = QuantizeAxis(Region.Min.Z, G.OriginZ, Size);
        R.MaxY = QuantizeAxis(Region.Max.Z, G.OriginZ, Size);
        break;
    case EPartitionAxisPlaneType::XY_Floor:
    case EPartitionAxisPlaneType::XYZ_Volume:
        R.MinX = QuantizeAxis(Region.Min.X, G.OriginX, Size);
        R.MaxX = QuantizeAxis(Region.Max.X, G.OriginX, Size);
        R.MinY = QuantizeAxis(Region.Min.Y, G.OriginY, Size);
        R.MaxY = QuantizeAxis(Region.Max.Y, G.OriginY, Size);
        R.MinZ = QuantizeAxis(Region.Min.Z, G.OriginZ, SizeZ);
        R.MaxZ = QuantizeAxis(Region.Max.Z, G.OriginZ, SizeZ);
        break;
    }
    return R;
}

bool CSpatialHash::InsertCell(const FCellDescriptor& Desc)
{
    if (Desc.Key.GridIndex >= Grids.size()) { return false; }
    const FGridDesc& G = Grids[Desc.Key.GridIndex];
    if (Desc.Key.Level < 0 || Desc.Key.Level >= G.LevelCount) { return false; }
    if (Cells.find(Desc.Key) != Cells.end()) { return false; }

    FCellDescriptor Stored = Desc;
    if (Stored.LoadType == ECellLoadType::Spatial && !Stored.Bounds.IsValid())
    {
        return false;
    }

    Cells.emplace(Stored.Key, Stored);

    if (Stored.Bounds.IsValid())
    {
        const FCoordRange R = ComputeBucketRange(G, Stored.Key.Level, Stored.Bounds);
        const std::int64_t SpanX = R.MaxX - R.MinX + 1;
        const std::int64_t SpanY = R.MaxY - R.MinY + 1;
        const std::int64_t SpanZ = R.MaxZ - R.MinZ + 1;

        if (SpanX > 0 && SpanY > 0 && SpanZ > 0
            && SpanX <= KMaxBucketsPerCell && SpanY <= KMaxBucketsPerCell && SpanZ <= KMaxBucketsPerCell
            && (SpanX * SpanY * SpanZ) <= KMaxBucketsPerCell)
        {
            for (std::int64_t Z = R.MinZ; Z <= R.MaxZ; ++Z)
            {
                for (std::int64_t Y = R.MinY; Y <= R.MaxY; ++Y)
                {
                    for (std::int64_t X = R.MinX; X <= R.MaxX; ++X)
                    {
                        const FCellKey BucketKey{ Stored.Key.GridIndex, Stored.Key.Level, X, Y, Z };
                        Buckets[BucketKey].push_back(Stored.Key);
                    }
                }
            }
        }
        else
        {
            LargeCells.push_back(Stored.Key);
        }
    }
    return true;
}

bool CSpatialHash::RemoveCell(const FCellKey& Key)
{
    auto It = Cells.find(Key);
    if (It == Cells.end()) { return false; }

    const FCellDescriptor Desc = It->second;
    Cells.erase(It);

    if (Desc.Bounds.IsValid() && Key.GridIndex < Grids.size())
    {
        const FGridDesc& G = Grids[Key.GridIndex];
        const FCoordRange R = ComputeBucketRange(G, Key.Level, Desc.Bounds);
        const std::int64_t SpanX = R.MaxX - R.MinX + 1;
        const std::int64_t SpanY = R.MaxY - R.MinY + 1;
        const std::int64_t SpanZ = R.MaxZ - R.MinZ + 1;

        if (SpanX > 0 && SpanY > 0 && SpanZ > 0
            && SpanX <= KMaxBucketsPerCell && SpanY <= KMaxBucketsPerCell && SpanZ <= KMaxBucketsPerCell
            && (SpanX * SpanY * SpanZ) <= KMaxBucketsPerCell)
        {
            for (std::int64_t Z = R.MinZ; Z <= R.MaxZ; ++Z)
            {
                for (std::int64_t Y = R.MinY; Y <= R.MaxY; ++Y)
                {
                    for (std::int64_t X = R.MinX; X <= R.MaxX; ++X)
                    {
                        const FCellKey BucketKey{ Key.GridIndex, Key.Level, X, Y, Z };
                        auto BIt = Buckets.find(BucketKey);
                        if (BIt != Buckets.end())
                        {
                            auto& Vec = BIt->second;
                            Vec.erase(std::remove(Vec.begin(), Vec.end(), Key), Vec.end());
                            if (Vec.empty()) { Buckets.erase(BIt); }
                        }
                    }
                }
            }
        }
        else
        {
            LargeCells.erase(std::remove(LargeCells.begin(), LargeCells.end(), Key), LargeCells.end());
        }
    }
    return true;
}

const FCellDescriptor* CSpatialHash::FindCell(const FCellKey& Key) const noexcept
{
    const auto It = Cells.find(Key);
    return (It != Cells.end()) ? &It->second : nullptr;
}

void CSpatialHash::QueryGridRegion(std::uint32_t GridIndex, const FBox3d& Region, std::vector<FCellKey>& OutKeys) const
{
    if (GridIndex >= Grids.size() || !Region.IsValid()) { return; }
    const FGridDesc& G = Grids[GridIndex];

    std::unordered_set<FCellKey, FCellKeyHasher> Seen;

    for (std::int32_t Level = 0; Level < G.LevelCount; ++Level)
    {
        const FCoordRange R = ComputeBucketRange(G, Level, Region);
        const std::int64_t SpanX = R.MaxX - R.MinX + 1;
        const std::int64_t SpanY = R.MaxY - R.MinY + 1;
        const std::int64_t SpanZ = R.MaxZ - R.MinZ + 1;

        // If query region covers too many buckets, fall back to scanning registered cells in this grid.
        if (SpanX <= 0 || SpanY <= 0 || SpanZ <= 0 || SpanX > 256 || SpanY > 256 || SpanZ > 256
            || (SpanX * SpanY * SpanZ) > 4096)
        {
            for (const auto& [K, D] : Cells)
            {
                if (K.GridIndex == GridIndex && K.Level == Level && D.Bounds.IsValid() && D.Bounds.Intersects(Region))
                {
                    if (Seen.insert(K).second) { OutKeys.push_back(K); }
                }
            }
            continue;
        }

        for (std::int64_t Z = R.MinZ; Z <= R.MaxZ; ++Z)
        {
            for (std::int64_t Y = R.MinY; Y <= R.MaxY; ++Y)
            {
                for (std::int64_t X = R.MinX; X <= R.MaxX; ++X)
                {
                    const FCellKey BucketKey{ GridIndex, Level, X, Y, Z };
                    const auto BIt = Buckets.find(BucketKey);
                    if (BIt == Buckets.end()) { continue; }
                    for (const FCellKey& CellKey : BIt->second)
                    {
                        if (!Seen.insert(CellKey).second) { continue; }
                        const auto CIt = Cells.find(CellKey);
                        if (CIt != Cells.end() && CIt->second.Bounds.IsValid() && CIt->second.Bounds.Intersects(Region))
                        {
                            OutKeys.push_back(CellKey);
                        }
                    }
                }
            }
        }
    }

    for (const FCellKey& K : LargeCells)
    {
        if (K.GridIndex != GridIndex || !Seen.insert(K).second) { continue; }
        const auto CIt = Cells.find(K);
        if (CIt != Cells.end() && CIt->second.Bounds.IsValid() && CIt->second.Bounds.Intersects(Region))
        {
            OutKeys.push_back(K);
        }
    }
}

void CSpatialHash::QueryRegion(const FBox3d& Region, std::vector<FCellKey>& OutKeys) const
{
    OutKeys.clear();
    if (!Region.IsValid()) { return; }
    for (std::uint32_t G = 0; G < Grids.size(); ++G)
    {
        QueryGridRegion(G, Region, OutKeys);
    }
    std::sort(OutKeys.begin(), OutKeys.end());
    OutKeys.erase(std::unique(OutKeys.begin(), OutKeys.end()), OutKeys.end());
}

void CSpatialHash::QueryAt(const FVec3d& Position, std::vector<FCellKey>& OutKeys) const
{
    OutKeys.clear();
    if (!Position.IsFinite()) { return; }

    std::unordered_set<FCellKey, FCellKeyHasher> Seen;
    for (std::uint32_t G = 0; G < Grids.size(); ++G)
    {
        for (std::int32_t L = 0; L < Grids[G].LevelCount; ++L)
        {
            const FCellKey BucketKey = Quantize(G, L, Position);
            const auto BIt = Buckets.find(BucketKey);
            if (BIt == Buckets.end()) { continue; }
            for (const FCellKey& CellKey : BIt->second)
            {
                if (!Seen.insert(CellKey).second) { continue; }
                const auto CIt = Cells.find(CellKey);
                if (CIt != Cells.end() && CIt->second.Bounds.IsValid() && CIt->second.Bounds.Contains(Position))
                {
                    OutKeys.push_back(CellKey);
                }
            }
        }
    }
    for (const FCellKey& K : LargeCells)
    {
        if (!Seen.insert(K).second) { continue; }
        const auto CIt = Cells.find(K);
        if (CIt != Cells.end() && CIt->second.Bounds.IsValid() && CIt->second.Bounds.Contains(Position))
        {
            OutKeys.push_back(K);
        }
    }
    std::sort(OutKeys.begin(), OutKeys.end());
}

} // namespace Maho::WorldPartitionDetail
