// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "SpatialHash.h"

#include <algorithm>
#include <cmath>

namespace Maho::WorldPartitionDetail
{
namespace
{

constexpr double KMaxQuantizeExtent = 1.0e15;
constexpr double KMaxQuantizeIndex  = 4.0e15;
constexpr double KUnboundedMin      = -1.0e9;
constexpr double KUnboundedMax      =  1.0e9;

[[nodiscard]] std::int64_t QuantizeComponent(double Coordinate, double CellSize, double Origin) noexcept
{
    if (!std::isfinite(Coordinate) || !(CellSize > 0.0))
    {
        return 0;
    }
    const double Relative = std::clamp(Coordinate - Origin, -KMaxQuantizeExtent, KMaxQuantizeExtent);
    const double Index    = std::floor(Relative / CellSize);
    if (!std::isfinite(Index))
    {
        return 0;
    }
    return static_cast<std::int64_t>(std::clamp(Index, -KMaxQuantizeIndex, KMaxQuantizeIndex));
}

} // namespace

FCellCoord3 QuantizeToLevel(const FGridDesc& Grid, std::int32_t Level, const FVec3d& WorldPos) noexcept
{
    const double Size  = GridCellSizeAtLevel(Grid, Level);
    const double SizeZ = GridCellSizeZAtLevel(Grid, Level);

    switch (Grid.AxisPlane)
    {
    case EPartitionAxisPlaneType::X_Strip:
        return { QuantizeComponent(WorldPos.X, Size, Grid.OriginX), 0, 0 };

    case EPartitionAxisPlaneType::XY_2D:
    case EPartitionAxisPlaneType::XY_Horizontal:
        return {
            QuantizeComponent(WorldPos.X, Size, Grid.OriginX),
            QuantizeComponent(WorldPos.Y, Size, Grid.OriginY),
            0
        };

    case EPartitionAxisPlaneType::XZ_Horizontal:
        return {
            QuantizeComponent(WorldPos.X, Size, Grid.OriginX),
            QuantizeComponent(WorldPos.Z, Size, Grid.OriginZ),
            0
        };

    case EPartitionAxisPlaneType::XY_Floor:
    case EPartitionAxisPlaneType::XYZ_Volume:
        return {
            QuantizeComponent(WorldPos.X, Size, Grid.OriginX),
            QuantizeComponent(WorldPos.Y, Size, Grid.OriginY),
            QuantizeComponent(WorldPos.Z, SizeZ, Grid.OriginZ)
        };
    }
    return {};
}

void QuantizeRangeToLevel(const FGridDesc& Grid, std::int32_t Level, const FBox3d& Region,
    FCellCoord3& OutMin, FCellCoord3& OutMax) noexcept
{
    OutMin = QuantizeToLevel(Grid, Level, Region.Min);
    OutMax = QuantizeToLevel(Grid, Level, Region.Max);
    if (OutMax.X < OutMin.X) { std::swap(OutMin.X, OutMax.X); }
    if (OutMax.Y < OutMin.Y) { std::swap(OutMin.Y, OutMax.Y); }
    if (OutMax.Z < OutMin.Z) { std::swap(OutMin.Z, OutMax.Z); }
}

FBox3d CellBoundsOf(const FGridDesc& Grid, std::int32_t Level,
    std::int64_t X, std::int64_t Y, std::int64_t Z) noexcept
{
    const double Size  = GridCellSizeAtLevel(Grid, Level);
    const double SizeZ = GridCellSizeZAtLevel(Grid, Level);

    switch (Grid.AxisPlane)
    {
    case EPartitionAxisPlaneType::X_Strip:
    {
        const double MinX = Grid.OriginX + static_cast<double>(X) * Size;
        return { { MinX, KUnboundedMin, KUnboundedMin }, { MinX + Size, KUnboundedMax, KUnboundedMax } };
    }
    case EPartitionAxisPlaneType::XY_2D:
    case EPartitionAxisPlaneType::XY_Horizontal:
    {
        const double MinX = Grid.OriginX + static_cast<double>(X) * Size;
        const double MinY = Grid.OriginY + static_cast<double>(Y) * Size;
        return { { MinX, MinY, KUnboundedMin }, { MinX + Size, MinY + Size, KUnboundedMax } };
    }
    case EPartitionAxisPlaneType::XZ_Horizontal:
    {
        const double MinX = Grid.OriginX + static_cast<double>(X) * Size;
        const double MinZ = Grid.OriginZ + static_cast<double>(Y) * Size;
        return { { MinX, KUnboundedMin, MinZ }, { MinX + Size, KUnboundedMax, MinZ + Size } };
    }
    case EPartitionAxisPlaneType::XY_Floor:
    case EPartitionAxisPlaneType::XYZ_Volume:
    {
        const double MinX = Grid.OriginX + static_cast<double>(X) * Size;
        const double MinY = Grid.OriginY + static_cast<double>(Y) * Size;
        const double MinZ = Grid.OriginZ + static_cast<double>(Z) * SizeZ;
        return { { MinX, MinY, MinZ }, { MinX + Size, MinY + Size, MinZ + SizeZ } };
    }
    }
    return {};
}

void CSpatialHash::Reset()
{
    Cells.clear();
}

bool CSpatialHash::Insert(const FCellKey& Key, const FBox3d& Bounds)
{
    if (!Bounds.IsValid())
    {
        return false;
    }
    return Cells.emplace(Key, Bounds).second;
}

bool CSpatialHash::Remove(const FCellKey& Key)
{
    return Cells.erase(Key) != 0;
}

bool CSpatialHash::Contains(const FCellKey& Key) const
{
    return Cells.find(Key) != Cells.end();
}

const FBox3d* CSpatialHash::FindBounds(const FCellKey& Key) const
{
    const auto It = Cells.find(Key);
    return (It != Cells.end()) ? &It->second : nullptr;
}

void CSpatialHash::Query(const FBox3d& Region, const std::vector<FGridDesc>& Grids,
    std::vector<FCellKey>& OutCells) const
{
    if (!Region.IsValid() || Cells.empty())
    {
        return;
    }

    for (std::uint32_t GridIndex = 0; GridIndex < static_cast<std::uint32_t>(Grids.size()); ++GridIndex)
    {
        const FGridDesc& Grid = Grids[GridIndex];
        if (!(Grid.CellSize > 0.0))
        {
            continue;
        }
        const std::int32_t Levels = std::clamp(Grid.LevelCount, 1, 32);
        for (std::int32_t Level = 0; Level < Levels; ++Level)
        {
            FCellCoord3 MinC{}, MaxC{};
            QuantizeRangeToLevel(Grid, Level, Region, MinC, MaxC);

            const FCellKey Lo{ GridIndex, Level, MinC.X, MinC.Y, MinC.Z };
            const FCellKey Hi{ GridIndex, Level, MaxC.X, MaxC.Y, MaxC.Z };
            for (auto It = Cells.lower_bound(Lo); It != Cells.end() && !(Hi < It->first); ++It)
            {
                const FCellKey& K = It->first;
                if (K.GridIndex != GridIndex || K.Level != Level)
                {
                    break;
                }
                if (K.CoordX >= MinC.X && K.CoordX <= MaxC.X
                    && K.CoordY >= MinC.Y && K.CoordY <= MaxC.Y
                    && K.CoordZ >= MinC.Z && K.CoordZ <= MaxC.Z
                    && It->second.Intersects(Region))
                {
                    OutCells.push_back(K);
                }
            }
        }
    }
}

void CSpatialHash::QueryCoordsAt(const FVec3d& Position, const std::vector<FGridDesc>& Grids,
    std::vector<FCellKey>& OutCells) const
{
    if (!Position.IsFinite())
    {
        return;
    }
    for (std::uint32_t GridIndex = 0; GridIndex < static_cast<std::uint32_t>(Grids.size()); ++GridIndex)
    {
        const FGridDesc& Grid = Grids[GridIndex];
        if (!(Grid.CellSize > 0.0))
        {
            continue;
        }
        const std::int32_t Levels = std::clamp(Grid.LevelCount, 1, 32);
        for (std::int32_t Level = 0; Level < Levels; ++Level)
        {
            const FCellCoord3 Coord = QuantizeToLevel(Grid, Level, Position);
            OutCells.push_back(FCellKey{ GridIndex, Level, Coord.X, Coord.Y, Coord.Z });
        }
    }
}

} // namespace Maho::WorldPartitionDetail
