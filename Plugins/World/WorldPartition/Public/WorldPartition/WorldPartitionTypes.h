// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Pure-value types for multi-dimensional WorldPartition (2D / 2.5D / 3D AAA open-world):
///        128-bit FEntityGuid, 3D FCellKey, axis-plane-parameterized FGridDesc, Sphere/Sector/Box
///        streaming sources, 64-bit DataLayers, HLOD layers, LevelInstance clusters, LWC origin state
///        & rebase events, and concurrency lease conflicts.
///
/// Zero ECS / Asset / VFS / RHI / Render / OS SDK dependencies.
#pragma once

#include <Math/IMath.h>
#include <Math/SpaceTraits.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

inline constexpr std::uint32_t KWorldPartitionSchemaVersion      = 3;
inline constexpr double        KWorldPartitionTileSize           = 16384.0;
inline constexpr double        KWorldPartitionMaxRelativeOffset  = 8192.0;
inline constexpr double        KWorldPartitionUnloadHysteresisRatio = 0.25;

[[nodiscard]] constexpr double UnloadRangeOf(double LoadingRange, double HysteresisRatio) noexcept
{
    return (LoadingRange > 0.0) ? LoadingRange * (1.0 + (HysteresisRatio > 0.0 ? HysteresisRatio : 0.0)) : 0.0;
}

/// @brief 128-bit stable persistent entity identity (`{High, Low}`).
struct FEntityGuid
{
    std::uint64_t High = 0;
    std::uint64_t Low  = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
    [[nodiscard]] constexpr bool operator==(const FEntityGuid&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FEntityGuid&) const noexcept = default;
    [[nodiscard]] constexpr bool operator<(const FEntityGuid& Rhs) const noexcept
    {
        return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
    }

    [[nodiscard]] constexpr std::uint64_t Hash() const noexcept
    {
        std::uint64_t Mixed = High * 0x9E3779B97F4A7C15ull
            ^ (Low + 0x7F4A7C159E3779B9ull + (High << 6) + (High >> 2));
        Mixed ^= Mixed >> 30;
        Mixed *= 0xBF58476D1CE4E5B9ull;
        Mixed ^= Mixed >> 27;
        Mixed *= 0x94D049BB133111EBull;
        Mixed ^= Mixed >> 31;
        return Mixed;
    }

    [[nodiscard]] std::string ToString() const
    {
        static constexpr char KDigits[] = "0123456789abcdef";
        std::string Text;
        Text.reserve(32);
        for (const std::uint64_t Half : { High, Low })
        {
            for (int Shift = 60; Shift >= 0; Shift -= 4)
            {
                Text.push_back(KDigits[(Half >> Shift) & 0x0Full]);
            }
        }
        return Text;
    }

    [[nodiscard]] static bool Parse(std::string_view Text, FEntityGuid& Out) noexcept
    {
        std::uint64_t Halves[2] = { 0, 0 };
        std::size_t   Digits    = 0;
        for (const char C : Text)
        {
            if (C == '-')
            {
                continue;
            }
            std::uint64_t Nibble = 0;
            if (C >= '0' && C <= '9')      { Nibble = static_cast<std::uint64_t>(C - '0'); }
            else if (C >= 'a' && C <= 'f') { Nibble = static_cast<std::uint64_t>(C - 'a') + 10ull; }
            else if (C >= 'A' && C <= 'F') { Nibble = static_cast<std::uint64_t>(C - 'A') + 10ull; }
            else { return false; }

            if (Digits >= 32) { return false; }
            Halves[Digits / 16] = (Halves[Digits / 16] << 4) | Nibble;
            ++Digits;
        }
        if (Digits != 32) { return false; }
        Out.High = Halves[0];
        Out.Low  = Halves[1];
        return true;
    }

    [[nodiscard]] static FEntityGuid FromName(std::string_view Name, std::uint64_t Salt = 0) noexcept
    {
        const auto Mix = [](std::uint64_t V) noexcept -> std::uint64_t
        {
            V ^= V >> 30; V *= 0xBF58476D1CE4E5B9ull;
            V ^= V >> 27; V *= 0x94D049BB133111EBull;
            V ^= V >> 31; return V;
        };
        std::uint64_t HLow  = 14695981039346656037ull;
        std::uint64_t HHigh = 14695981039346656037ull ^ 0x9E3779B97F4A7C15ull;
        for (const char C : Name)
        {
            const std::uint64_t B = static_cast<std::uint64_t>(static_cast<unsigned char>(C));
            HLow  = (HLow ^ B) * 1099511628211ull;
            HHigh = (HHigh ^ B) * 1099511628211ull;
        }
        HLow  ^= Salt;
        HHigh += Salt * 0x9E3779B97F4A7C15ull;
        FEntityGuid Result{ Mix(HHigh), Mix(HLow) };
        if (!Result.IsValid()) { Result.Low = 1; }
        return Result;
    }
};

struct FEntityGuidHasher
{
    [[nodiscard]] std::size_t operator()(const FEntityGuid& Guid) const noexcept
    {
        return static_cast<std::size_t>(Guid.Hash() ^ (Guid.Hash() >> 32));
    }
};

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

enum class ELeaseType : std::uint8_t
{
    Region = 0,
    Entity = 1,
};

enum class ELeaseConflictType : std::uint8_t
{
    None            = 0,
    HeldByOther     = 1,
    StaleRevision   = 2,
    InvalidArgument = 3,
};

enum class EStreamingSourceShapeType : std::uint8_t
{
    Sphere = 0, ///< Omnidirectional radius (2D circle / 3D sphere depending on grid plane)
    Sector = 1, ///< Directional cone/sector on primary plane
    Box    = 2, ///< Axis-aligned viewport / frustum box (ideal for 2D / 2.5D ortho cameras)
};

/// @brief Multi-dimensional grid specification supporting 1D strip, 2D plane, 2.5D floors,
///        3D Y-up (XZ horizontal), 3D Z-up (XY horizontal), and 3D volumetric partitioning.
struct FGridDesc
{
    std::string             Name;
    EGridType               GridType     = EGridType::MainArch;
    EPartitionAxisPlaneType AxisPlane    = EPartitionAxisPlaneType::XZ_Horizontal;
    double                  CellSize     = 256.0; ///< Primary horizontal/X-Y cell size (metres)
    double                  CellSizeZ    = 0.0;   ///< Vertical/floor size for XYZ_Volume / XY_Floor (<=0 uses CellSize)
    double                  LoadingRange = 512.0; ///< Metres
    double                  OriginX      = 0.0;
    double                  OriginY      = 0.0;
    double                  OriginZ      = 0.0;
    std::int32_t            LevelCount   = 1;     ///< [1, 32]
    std::int32_t            Priority     = 0;     ///< Lower value = higher priority
};

[[nodiscard]] inline double GridCellSizeAtLevel(const FGridDesc& Grid, std::int32_t Level) noexcept
{
    if (!(Grid.CellSize > 0.0) || Level < 0 || Level > 31)
    {
        return Grid.CellSize;
    }
    return Grid.CellSize * static_cast<double>(std::uint64_t{ 1 } << static_cast<unsigned>(Level));
}

[[nodiscard]] inline double GridCellSizeZAtLevel(const FGridDesc& Grid, std::int32_t Level) noexcept
{
    const double BaseZ = (Grid.CellSizeZ > 0.0) ? Grid.CellSizeZ : Grid.CellSize;
    if (!(BaseZ > 0.0) || Level < 0 || Level > 31)
    {
        return BaseZ;
    }
    if (Grid.AxisPlane == EPartitionAxisPlaneType::XY_Floor)
    {
        return BaseZ; // Discrete floors stay 1:1 with floor stride across levels.
    }
    return BaseZ * static_cast<double>(std::uint64_t{ 1 } << static_cast<unsigned>(Level));
}

/// @brief Stable deterministic identity for any 1D / 2D / 2.5D / 3D cell.
struct FCellKey
{
    std::uint32_t GridIndex = 0;
    std::int32_t  Level     = 0;
    std::int64_t  CoordX    = 0;
    std::int64_t  CoordY    = 0;
    std::int64_t  CoordZ    = 0; ///< 0 for 1D/2D/horizontal grids; floor for XY_Floor; Z/Y-cell for XYZ_Volume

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
        Mixed ^= Mixed >> 30;
        Mixed *= 0xBF58476D1CE4E5B9ull;
        Mixed ^= Mixed >> 27;
        Mixed *= 0x94D049BB133111EBull;
        Mixed ^= Mixed >> 31;
        return Mixed;
    }
};

struct FCellKeyHasher
{
    [[nodiscard]] std::size_t operator()(const FCellKey& Key) const noexcept
    {
        return static_cast<std::size_t>(Key.Hash() ^ (Key.Hash() >> 32));
    }
};

struct FCellDescriptor
{
    FCellKey      Key{};
    FBox3d        Bounds{};
    std::uint64_t DataLayerMask  = 0;
    std::uint32_t InstanceCount  = 0;
    std::uint32_t ActionCount    = 0;
    std::uint32_t EstimatedCost  = 1; ///< Optional cost weight for weighted budget gating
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
    FVec3d                    Velocity{};          ///< Optional velocity for look-ahead prediction (m/s)
    double                    LookAheadSeconds   = 0.0;
    EStreamingSourceShapeType ShapeType          = EStreamingSourceShapeType::Sphere;
    double                    Radius             = 0.0;   ///< <= 0 uses grid's LoadingRange
    FVec3d                    BoxHalfExtents{};           ///< Used when ShapeType == Box
    double                    SectorAngleDegrees = 180.0;
    double                    FacingYawDegrees   = 0.0;
    bool                      bActivate          = true;  ///< false = preload to Loaded only
    std::int32_t              Priority           = 0;
};

struct FDataLayerDesc
{
    std::string         Name;
    std::string         ParentName;
    std::uint32_t       LayerBit         = 0; ///< [0, 63]
    EDataLayerStateType InitialStateType = EDataLayerStateType::Activated;
    bool                bIsExternalCap   = false;
    std::int32_t        Priority         = 0;
};

struct FWorldOriginState
{
    FVec3d              Origin{};
    ELwcPolicyType      Policy          = ELwcPolicyType::TileRebase;
    ERebaseAxisMaskType RebaseAxes      = ERebaseAxisMaskType::XYZ;
    double              TileSize        = KWorldPartitionTileSize;
    double              RebaseThreshold = KWorldPartitionMaxRelativeOffset * 0.5;
    std::uint64_t       RebaseCount     = 0;

    [[nodiscard]] constexpr FVec3 ToRelativeFloat(const FVec3d& Absolute) const noexcept
    {
        if (Policy == ELwcPolicyType::Disabled)
        {
            return Absolute.ToFloat();
        }
        return {
            static_cast<float>(Absolute.X - Origin.X),
            static_cast<float>(Absolute.Y - Origin.Y),
            static_cast<float>(Absolute.Z - Origin.Z)
        };
    }

    [[nodiscard]] constexpr FVec3d ToAbsoluteDouble(const FVec3& Relative) const noexcept
    {
        if (Policy == ELwcPolicyType::Disabled)
        {
            return FVec3d::FromFloat(Relative);
        }
        return {
            Origin.X + static_cast<double>(Relative.X),
            Origin.Y + static_cast<double>(Relative.Y),
            Origin.Z + static_cast<double>(Relative.Z)
        };
    }

    [[nodiscard]] constexpr FVec2 ToRelativeFloat2D(const FVec2d& Absolute) const noexcept
    {
        if (Policy == ELwcPolicyType::Disabled)
        {
            return Absolute.ToFloat();
        }
        return {
            static_cast<float>(Absolute.X - Origin.X),
            static_cast<float>(Absolute.Y - Origin.Y)
        };
    }

    [[nodiscard]] constexpr FVec2d ToAbsoluteDouble2D(const FVec2& Relative) const noexcept
    {
        if (Policy == ELwcPolicyType::Disabled)
        {
            return FVec2d::FromFloat(Relative);
        }
        return {
            Origin.X + static_cast<double>(Relative.X),
            Origin.Y + static_cast<double>(Relative.Y)
        };
    }
};

struct FWorldPartitionStats
{
    std::uint32_t GridCount      = 0;
    std::uint32_t CellCount      = 0;
    std::uint32_t UnloadedCount  = 0;
    std::uint32_t LoadingCount   = 0;
    std::uint32_t LoadedCount    = 0;
    std::uint32_t ActivatedCount = 0;
    std::uint32_t UnloadingCount = 0;

    std::uint32_t LastLoadCount           = 0;
    std::uint32_t LastActivateCount       = 0;
    std::uint32_t LastDeactivateCount     = 0;
    std::uint32_t LastUnloadCount         = 0;
    std::uint32_t HysteresisRetainedCount = 0;
    std::uint32_t PendingCount            = 0;
    std::uint32_t DataLayerEpoch          = 0;

    std::uint64_t UpdateCount  = 0;
    double        WorldOriginX = 0.0;
    double        WorldOriginY = 0.0;
    double        WorldOriginZ = 0.0;
    double        TileSize     = KWorldPartitionTileSize;
    std::uint64_t RebaseCount  = 0;

    std::uint32_t HlodLayerCount          = 0;
    std::uint32_t HlodProxyCellCount      = 0;
    std::uint32_t HlodProxyActivatedCount = 0;
    std::uint32_t HlodProxyLoadedCount    = 0;
    std::uint32_t LastHlodActivateCount   = 0;
    std::uint32_t LastHlodDeactivateCount = 0;
    std::uint32_t HlodFailoverCount       = 0;
    std::uint32_t HlodRollbackCount       = 0;

    std::uint32_t LevelInstanceCount  = 0;
    std::uint32_t PackedClusterCount  = 0;
    std::uint32_t PackedInstanceCount = 0;
    std::uint32_t PackedDroppedCount  = 0;

    std::uint64_t OriginRebaseEventSequence = 0;
    std::uint32_t OriginRebaseEventCount    = 0;
};

struct FInstanceAssetKey
{
    std::uint64_t High = 0;
    std::uint64_t Low  = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
    [[nodiscard]] constexpr bool operator==(const FInstanceAssetKey&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FInstanceAssetKey&) const noexcept = default;
    [[nodiscard]] constexpr bool operator<(const FInstanceAssetKey& Rhs) const noexcept
    {
        return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
    }

    [[nodiscard]] constexpr std::uint64_t Hash() const noexcept
    {
        std::uint64_t Mixed = High * 0x9E3779B97F4A7C15ull ^ (Low + 0x7F4A7C159E3779B9ull);
        Mixed ^= Mixed >> 30; Mixed *= 0xBF58476D1CE4E5B9ull;
        Mixed ^= Mixed >> 27; Mixed *= 0x94D049BB133111EBull;
        Mixed ^= Mixed >> 31; return Mixed;
    }
};

enum class EHlodLayerType : std::uint8_t
{
    Instancing      = 0,
    MergedMesh      = 1,
    SimplifiedMesh  = 2,
    ApproximateMesh = 3,
    TileProxy2D     = 4, ///< Low-res 2D / 2.5D macro-tile / overview proxy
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
    FVec3d        Translation{};
    FVec3d        RotationEulerRadians{};
    FVec3d        Scale{ 1.0, 1.0, 1.0 };
    FBox3d        Bounds{};
    std::uint32_t SourceInstanceCount = 0;
    std::uint32_t Revision            = 0;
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

struct FWorldOriginRebaseEvent
{
    std::uint64_t Sequence    = 0;
    FVec3d        OldOrigin{};
    FVec3d        NewOrigin{};
    FVec3d        Delta{};
    FVec3d        Focus{};
    std::uint64_t RebaseCount = 0;
};

} // namespace Maho
