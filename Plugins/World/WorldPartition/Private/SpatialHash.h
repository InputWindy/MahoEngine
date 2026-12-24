// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

namespace Maho::WorldPartitionDetail
{

/// @brief True hash-bucketed multi-grid spatial hash:
///        - O(1) cell lookup by `FCellKey`
///        - O(local buckets) region & point queries (never scans full world rows/floors)
///        - Handles oversized cells spanning multiple grid coordinates via multi-bucket indexing
///        - Never fabricates unregistered phantom cells in `QueryAt` / `QueryRegion`
class CSpatialHash
{
public:
    void Reset();
    void ClearCells();

    bool AddGrid(const FGridDesc& Desc);
    [[nodiscard]] std::span<const FGridDesc> GetGrids() const noexcept { return Grids; }
    [[nodiscard]] std::int32_t FindGridIndex(std::string_view Name) const noexcept;

    [[nodiscard]] FCellKey Quantize(std::uint32_t GridIndex, std::int32_t Level, const FVec3d& Position) const noexcept;
    [[nodiscard]] FBox3d CellBoundsOf(const FCellKey& Key) const noexcept;

    bool InsertCell(const FCellDescriptor& Desc);
    bool RemoveCell(const FCellKey& Key);
    [[nodiscard]] const FCellDescriptor* FindCell(const FCellKey& Key) const noexcept;
    [[nodiscard]] std::uint32_t GetCellCount() const noexcept { return static_cast<std::uint32_t>(Cells.size()); }

    /// @brief Queries strictly registered cells whose `Bounds` intersect `Region` (sorted deterministically).
    void QueryRegion(const FBox3d& Region, std::vector<FCellKey>& OutKeys) const;

    /// @brief Queries strictly registered cells intersecting `Region` in a single grid + level (used by Streaming).
    void QueryGridRegion(std::uint32_t GridIndex, const FBox3d& Region, std::vector<FCellKey>& OutKeys) const;

    /// @brief Queries strictly registered cells whose `Bounds.Contains(Position)` is true.
    void QueryAt(const FVec3d& Position, std::vector<FCellKey>& OutKeys) const;

    [[nodiscard]] const std::unordered_map<FCellKey, FCellDescriptor, FCellKeyHasher>& GetAllCells() const noexcept
    {
        return Cells;
    }

private:
    struct FCoordRange
    {
        std::int64_t MinX = 0, MaxX = 0;
        std::int64_t MinY = 0, MaxY = 0;
        std::int64_t MinZ = 0, MaxZ = 0;
    };

    [[nodiscard]] FCoordRange ComputeBucketRange(const FGridDesc& Grid, std::int32_t Level,
        const FBox3d& Region) const noexcept;

    std::vector<FGridDesc> Grids;
    std::unordered_map<FCellKey, FCellDescriptor, FCellKeyHasher>       Cells;
    std::unordered_map<FCellKey, std::vector<FCellKey>, FCellKeyHasher> Buckets;
    /// @brief Cells whose bounds span an excessively large number of buckets (> 64) live here as fallback.
    std::vector<FCellKey> LargeCells;
};

} // namespace Maho::WorldPartitionDetail
