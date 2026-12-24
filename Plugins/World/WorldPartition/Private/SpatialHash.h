// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace Maho::WorldPartitionDetail
{

struct FCellCoord3
{
    std::int64_t X = 0;
    std::int64_t Y = 0;
    std::int64_t Z = 0;
};

[[nodiscard]] FCellCoord3 QuantizeToLevel(const FGridDesc& Grid, std::int32_t Level,
    const FVec3d& WorldPos) noexcept;

void QuantizeRangeToLevel(const FGridDesc& Grid, std::int32_t Level, const FBox3d& Region,
    FCellCoord3& OutMin, FCellCoord3& OutMax) noexcept;

[[nodiscard]] FBox3d CellBoundsOf(const FGridDesc& Grid, std::int32_t Level,
    std::int64_t X, std::int64_t Y, std::int64_t Z) noexcept;

/// @brief Deterministic multi-scale spatial hash ordered by `FCellKey` supporting 1D/2D/2.5D/3D planes.
class CSpatialHash
{
public:
    void Reset();
    [[nodiscard]] bool Insert(const FCellKey& Key, const FBox3d& Bounds);
    [[nodiscard]] bool Remove(const FCellKey& Key);
    [[nodiscard]] bool Contains(const FCellKey& Key) const;
    [[nodiscard]] const FBox3d* FindBounds(const FCellKey& Key) const;

    void Query(const FBox3d& Region, const std::vector<FGridDesc>& Grids,
        std::vector<FCellKey>& OutCells) const;

    void QueryCoordsAt(const FVec3d& Position, const std::vector<FGridDesc>& Grids,
        std::vector<FCellKey>& OutCells) const;

    [[nodiscard]] std::size_t GetCellCount() const noexcept { return Cells.size(); }

private:
    std::map<FCellKey, FBox3d> Cells;
};

} // namespace Maho::WorldPartitionDetail
