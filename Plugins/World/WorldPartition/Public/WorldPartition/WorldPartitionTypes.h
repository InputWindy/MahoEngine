// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Pure-value types for multi-dimensional WorldPartition (2D / 2.5D / 3D open-world streaming):
///        3D FCellKey, axis-plane FGridDesc, Sphere/Sector/Box streaming sources, 64-bit DataLayers,
///        HLOD layers, and LevelInstance packed clusters.
///
/// v2 Cleanliness:
///   - `FEntityGuid`, `FInstanceAssetKey`, `FWorldOriginState`, and `FWorldOriginRebaseEvent` live in
///     `WorldTypes/WorldTypes.h` so non-streaming games never depend on WorldPartition.
///   - Editor/Authoring multi-user leases live in the separate `SpatialLease` plugin.
#pragma once

#include <Math/IMath.h>
#include <Math/SpaceTraits.h>
#include <WorldTypes/WorldTypes.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

inline constexpr double KWorldPartitionUnloadHysteresisRatio = 0.25;

[[nodiscard]] constexpr double UnloadRangeOf(double LoadingRange, double HysteresisRatio) noexcept
{
    return (LoadingRange > 0.0) ? LoadingRange * (1.0 + (HysteresisRatio > 0.0 ? HysteresisRatio : 0.0)) : 0.0;
}

enum class ECellLoadType : std::uint8_t
{
    Spatial      = 0,
    AlwaysLoaded = 1,
    NonSpatial   = 2,
};

enum class ECellStateType : std::uint8_t
{
    Unloaded  = 0,
    Loading   = 1,
    Loaded    = 2,
    Activated = 3,
    Unloading = 4,
};

enum class EGridType : std::uint8_t
{
    SmallProps = 0,
    MainArch   = 1,
    Landmark   = 2,
    Custom     = 3,
};

enum class EDataLayerStateType : std::uint8_t
{
    Unloaded  = 0,
    Loaded    = 1,
    Activated = 2,
};

enum class EStreamingSourceShapeType : std::uint8_t
{
    Sphere = 0,
    Sector = 1,
    Box    = 2,
};

struct FGridDesc
{
    std::string             Name;
    EGridType               GridType             = EGridType::MainArch;
    EPartitionAxisPlaneType AxisPlane            = EPartitionAxisPlaneType::XZ_Horizontal;
    double                  CellSize             = 256.0;
    double                  CellSizeZ            = 0.0;
    double                  LoadingRange         = 512.0;
    double                  UnloadHysteresisRatio = KWorldPartitionUnloadHysteresisRatio;
    double                  OriginX              = 0.0;
    double                  OriginY              = 0.0;
    double                  OriginZ              = 0.0;
    std::int32_t            LevelCount           = 1; ///< [1, 32]
    std::int32_t            Priority             = 0; ///< Lower = higher priority
};

[[nodiscard]] inline double GridCellSizeAtLevel(const FGridDesc& Grid, std::int32_t Level) noexcept
{
    if (!(Grid.CellSize > 0.0) || Level < 0 || Level > 31) { return Grid.CellSize; }
    return Grid.CellSize * static_cast<double>(std::uint64_t{ 1 } << static_cast<unsigned>(Level));
}

[[nodiscard]] inline double GridCellSizeZAtLevel(const FGridDesc& Grid, std::int32_t Level) noexcept
{
    const double BaseZ = (Grid.CellSizeZ > 0.0) ? Grid.CellSizeZ : Grid.CellSize;
    if (!(BaseZ > 0.0) || Level < 0 || Level > 31) { return BaseZ; }
    if (Grid.AxisPlane == EPartitionAxisPlaneType::XY_Floor)
    {
        return BaseZ;
    }
    return BaseZ * static_cast<double>(std::uint64_t{ 1 } << static_cast<unsigned>(Level));
}

struct FCellKey
{
    std::uint32_t GridIndex = 0;
    std::int32_t  Level     = 0;
    std::int64_t  CoordX    = 0;
    std::int64_t  CoordY    = 0;
    std::int64_t  CoordZ    = 0;

    [[nodiscard]] constexpr bool operator==(const FCellKey&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FCellKey&) const noexcept = default;

    [[nodiscard]] constexpr bool operator<(const FCellKey& Rhs) const noexcept
    {
        if (GridIndex != Rhs.GridIndex) { return GridIndex < Rhs.GridIndex; }
        if (Level != Rhs.Level)         { return Level < Rhs.Level; }
        if (CoordZ != Rhs.CoordZ)       { return CoordZ < Rhs.CoordZ; }
        if (CoordY != Rhs.CoordY)       { return CoordY < Rhs.CoordY; }
        return CoordX < Rhs.CoordX;
    }

    [[nodiscard]] constexpr std::uint64_t Hash() const noexcept
    {
        const std::uint64_t Grid = static_cast<std::uint64_t>(GridIndex);
        const std::uint64_t Lev  = static_cast<std::uint64_t>(static_cast<std::uint32_t>(Level));
        std::uint64_t Mixed = (static_cast<std::uint64_t>(CoordX) * 0x9E3779B97F4A7C15ull)
            ^ (static_cast<std::uint64_t>(CoordY) * 0xC2B2AE3D27D4EB4Full)
            ^ (static_cast<std::uint64_t>(CoordZ) * 0x94D049BB133111EBull)
            ^ (Grid << 32) ^ Lev;
        Mixed ^= Mixed >> 30; Mixed *= 0xBF58476D1CE4E5B9ull;
        Mixed ^= Mixed >> 27; Mixed *= 0x94D049BB133111EBull;
        Mixed ^= Mixed >> 31;
        return Mixed;
    }
};

struct FCellKeyHasher
{
    [[nodiscard]] std::size_t operator()(const FCellKey& Key) const noexcept
    {
        const std::uint64_t H = Key.Hash();
        return static_cast<std::size_t>(H ^ (H >> 32));
    }
};

struct FCellDescriptor
{
    FCellKey      Key{};
    FBox3d        Bounds{}; ///< Must be valid for Spatial cells; optional for AlwaysLoaded/NonSpatial
    std::uint64_t DataLayerMask  = 0;
    std::int32_t  Priority       = 0;
    ECellLoadType LoadType       = ECellLoadType::Spatial;
    std::int32_t  HlodLayerIndex = -1;
    FCellKey      ProxyCellKey{};
    bool          bHlodProxy     = false;
};

struct FStreamingSourceDesc
{
    std::string               Name;
    FVec3d                    Location{};
    FVec3d                    Velocity{};
    double                    LookAheadSeconds   = 0.0;
    EStreamingSourceShapeType ShapeType          = EStreamingSourceShapeType::Sphere;
    double                    Radius             = 0.0; ///< <= 0 uses grid LoadingRange
    FVec3d                    BoxHalfExtents{};
    double                    SectorAngleDegrees = 180.0; ///< Full cone angle in (0, 360); >=360 = omnidirectional
    double                    FacingYawDegrees   = 0.0;
    bool                      bActivate          = true;  ///< false = preload to Loaded only
};

struct FDataLayerDesc
{
    std::string         Name;
    std::string         ParentName;
    std::uint32_t       LayerBit         = 0; ///< [0, 63]
    EDataLayerStateType InitialStateType = EDataLayerStateType::Activated;
};

/// @brief Read-only runtime snapshot of one registered DataLayer for diagnostics/inspection.
struct FDataLayerInspectInfo
{
    std::string         Name;
    std::string         ParentName;
    std::uint32_t       LayerBit       = 0;
    EDataLayerStateType LocalState     = EDataLayerStateType::Activated;
    EDataLayerStateType EffectiveState = EDataLayerStateType::Activated;
};

/// @brief Read-only runtime snapshot of one cell in `IWorldPartitionSession`.
struct FCellInspectInfo
{
    FCellKey       Key{};
    ECellStateType StateType      = ECellStateType::Unloaded;
    std::uint64_t  LoadGeneration = 0;
    std::int32_t   Priority       = 0;
    std::uint64_t  DataLayerMask  = 0;
    bool           bHlodProxy     = false;
    bool           bAlwaysLoaded  = false;
    bool           bSpatiallyLoaded = true;
};

struct FWorldPartitionStats
{
    std::uint32_t GridCount               = 0;
    std::uint32_t CellCount               = 0;
    std::uint32_t UnloadedCount           = 0;
    std::uint32_t LoadingCount            = 0;
    std::uint32_t LoadedCount             = 0;
    std::uint32_t ActivatedCount          = 0;
    std::uint32_t UnloadingCount          = 0;

    std::uint32_t LastLoadCount           = 0;
    std::uint32_t LastActivateCount       = 0;
    std::uint32_t LastDeactivateCount     = 0;
    std::uint32_t LastUnloadCount         = 0;
    std::uint32_t LastLoadFailureCount    = 0;
    std::uint32_t HysteresisRetainedCount = 0;
    std::uint32_t PendingCount            = 0;
    std::uint32_t DataLayerEpoch          = 0;
    std::uint64_t UpdateCount             = 0;

    std::uint32_t HlodLayerCount          = 0;
    std::uint32_t HlodProxyCellCount      = 0;
    std::uint32_t HlodProxyActivatedCount = 0;
    std::uint32_t HlodProxyLoadedCount    = 0;
    std::uint32_t LastHlodActivateCount   = 0;
    std::uint32_t LastHlodDeactivateCount = 0;
    std::uint32_t HlodRollbackCount       = 0;

    std::uint32_t LevelInstanceCount      = 0;
    std::uint32_t PackedClusterCount      = 0;
    std::uint32_t PackedInstanceCount     = 0;
    std::uint32_t PackedDroppedCount      = 0;
};

enum class EHlodLayerType : std::uint8_t
{
    Instancing      = 0,
    MergedMesh      = 1,
    SimplifiedMesh  = 2,
    ApproximateMesh = 3,
    TileProxy2D     = 4,
};

struct FHlodLayerDesc
{
    std::string    Name;
    std::string    ParentLayerName;
    EHlodLayerType LayerType    = EHlodLayerType::Instancing;
    double         CellSize     = 1024.0;
    double         LoadingRange = 5000.0;
    std::string    GridName;
    std::int32_t   Priority     = 0;
};

struct FLevelInstancePlacement
{
    FInstanceAssetKey MeshKey{};
    FInstanceAssetKey MaterialKey{};
    FVec3d            Translation{};
    FVec3d            RotationEulerRadians{};
    FVec3d            Scale{ 1.0, 1.0, 1.0 };
    FEntityGuid       EntityGuid{};
};

struct FPackedInstanceCluster
{
    FInstanceAssetKey  MeshKey{};
    FInstanceAssetKey  MaterialKey{};
    FVec3d             Origin{};
    std::vector<FVec3> RelativeTranslations;
    std::vector<FVec3> RelativeRotations;
    std::vector<FVec3> RelativeScales;

    [[nodiscard]] std::uint32_t InstanceCount() const noexcept
    {
        return static_cast<std::uint32_t>(
            std::min({ RelativeTranslations.size(), RelativeRotations.size(), RelativeScales.size() }));
    }

    [[nodiscard]] bool IsValid() const noexcept
    {
        return !RelativeTranslations.empty()
            && RelativeTranslations.size() == RelativeRotations.size()
            && RelativeTranslations.size() == RelativeScales.size();
    }

    [[nodiscard]] FVec3d AbsoluteTranslation(std::uint32_t Index) const noexcept
    {
        if (Index >= InstanceCount()) { return Origin; }
        const FVec3& Rel = RelativeTranslations[Index];
        return { Origin.X + static_cast<double>(Rel.X),
                 Origin.Y + static_cast<double>(Rel.Y),
                 Origin.Z + static_cast<double>(Rel.Z) };
    }
};

struct FLevelInstanceDesc
{
    FEntityGuid   InstanceGuid{};
    std::string   Name;
    std::string   GridName;
    std::uint64_t DataLayerMask = 0;
    FBox3d        Bounds{}; ///< Empty by default; PackLevelInstanceClusters computes exact bounds
    std::uint32_t SourceInstanceCount = 0;
    std::vector<FPackedInstanceCluster> Clusters;
};

struct FLevelInstancePackStats
{
    std::uint32_t SourceInstanceCount   = 0;
    std::uint32_t ClusterCount          = 0;
    std::uint32_t PackedInstanceCount   = 0;
    std::uint32_t DistinctMeshCount     = 0;
    std::uint32_t DistinctMaterialCount = 0;
    std::uint32_t DroppedInstanceCount  = 0;
    double        CompressionRatio      = 1.0;
};

} // namespace Maho
