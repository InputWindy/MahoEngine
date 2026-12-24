// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Dimensional space templates & traits (`ESpaceDimType`, `EPartitionAxisPlaneType`,
///        `ELwcPolicyType`, `TSpaceTraits<Dim>`): unified coordinate/partition/transform vocabulary
///        shared by 2D, 2.5D, and 3D AAA open-world games.
#pragma once

#include <Math/IMath.h>

#include <cstdint>

namespace Maho
{

/// @brief First-class world dimensionality.
enum class ESpaceDimType : std::uint8_t
{
    Space2D   = 0, ///< Pure 2D: (X, Y) + rotation angle + sorting layer/order
    Space2_5D = 1, ///< 2.5D (isometric / HD-2D / multi-floor): 2D plane (X, Y) + real elevation + floor
    Space3D   = 2, ///< Full 3D open world: (X, Y, Z) + quaternion + optional 3D volume partition
};

/// @brief Explicit partition axis topology so math up-axis and partition axes never silently disagree.
enum class EPartitionAxisPlaneType : std::uint8_t
{
    XY_2D         = 0, ///< 2D grid on (X, Y), CoordZ == 0
    XZ_Horizontal = 1, ///< 3D Y-up horizontal grid on (X, Z), CoordZ == 0 (default for 3D Y-up)
    XY_Horizontal = 2, ///< 3D Z-up horizontal grid on (X, Y), CoordZ == 0 (legacy Maho2/UE Z-up)
    XYZ_Volume    = 3, ///< Full 3D volumetric grid on (X, Y, Z) (caves, skyscrapers, space)
    X_Strip       = 4, ///< 1D horizontal strip on X (side-scrollers, endless runners)
    XY_Floor      = 5, ///< 2.5D grid on (X, Y) + discrete floor index on CoordZ
};

/// @brief Large World Coordinates (LWC) policy.
enum class ELwcPolicyType : std::uint8_t
{
    Disabled   = 0, ///< Origin stays at (0,0,0), zero rebase overhead for small/single-screen worlds
    TileRebase = 1, ///< Double D1 simulation origin snaps to tile grid; D2 relative f32 stays sub-mm
};

/// @brief Axis bitmask for LWC origin rebasing.
enum class ERebaseAxisMaskType : std::uint8_t
{
    None = 0,
    X    = 1u << 0,
    Y    = 1u << 1,
    Z    = 1u << 2,
    XY   = X | Y,
    XZ   = X | Z,
    XYZ  = X | Y | Z,
};

[[nodiscard]] constexpr bool HasRebaseAxis(ERebaseAxisMaskType Mask, ERebaseAxisMaskType Bit) noexcept
{
    return (static_cast<std::uint8_t>(Mask) & static_cast<std::uint8_t>(Bit)) != 0;
}

/// @brief Dimensional space specialization traits.
template <ESpaceDimType Dim>
struct TSpaceTraits;

template <>
struct TSpaceTraits<ESpaceDimType::Space2D>
{
    static constexpr ESpaceDimType           Dimension           = ESpaceDimType::Space2D;
    static constexpr EPartitionAxisPlaneType DefaultAxisPlane    = EPartitionAxisPlaneType::XY_2D;
    static constexpr ERebaseAxisMaskType     DefaultRebaseAxes   = ERebaseAxisMaskType::XY;
    static constexpr std::uint32_t           AxisCount           = 2;

    using FAbsPos    = FVec2d;
    using FRelPos    = FVec2;
    using FAbsBox    = FBox2d;
    using FRelAabb   = FAabb2;
    using FTransform = FTransform2D;

    [[nodiscard]] static constexpr FVec3d ToVec3d(const FVec2d& P) noexcept { return { P.X, P.Y, 0.0 }; }
    [[nodiscard]] static constexpr FVec2d FromVec3d(const FVec3d& P) noexcept { return { P.X, P.Y }; }

    [[nodiscard]] static constexpr FBox3d ToBox3d(const FBox2d& B) noexcept
    {
        return { { B.Min.X, B.Min.Y, -1.0 }, { B.Max.X, B.Max.Y, 1.0 } };
    }

    [[nodiscard]] static constexpr FBox2d FromBox3d(const FBox3d& B) noexcept
    {
        return { { B.Min.X, B.Min.Y }, { B.Max.X, B.Max.Y } };
    }

    [[nodiscard]] static FTransform2D ComposeTransform(const FTransform2D& Parent, const FTransform2D& Local) noexcept
    {
        const float C = std::cos(Parent.RotationRad);
        const float S = std::sin(Parent.RotationRad);
        const double Sx = Local.Position.X * static_cast<double>(Parent.Scale.X);
        const double Sy = Local.Position.Y * static_cast<double>(Parent.Scale.Y);
        FTransform2D Out{};
        Out.Position     = { Parent.Position.X + Sx * C - Sy * S, Parent.Position.Y + Sx * S + Sy * C };
        Out.RotationRad  = Parent.RotationRad + Local.RotationRad;
        Out.Scale        = { Parent.Scale.X * Local.Scale.X, Parent.Scale.Y * Local.Scale.Y };
        Out.SortingLayer = (Local.SortingLayer != 0) ? Local.SortingLayer : Parent.SortingLayer;
        Out.OrderInLayer = Parent.OrderInLayer + Local.OrderInLayer;
        return Out;
    }
};

template <>
struct TSpaceTraits<ESpaceDimType::Space2_5D>
{
    static constexpr ESpaceDimType           Dimension           = ESpaceDimType::Space2_5D;
    static constexpr EPartitionAxisPlaneType DefaultAxisPlane    = EPartitionAxisPlaneType::XY_Floor;
    static constexpr ERebaseAxisMaskType     DefaultRebaseAxes   = ERebaseAxisMaskType::XY;
    static constexpr std::uint32_t           AxisCount           = 3;

    using FAbsPos    = FVec3d;
    using FRelPos    = FVec3;
    using FAbsBox    = FBox3d;
    using FRelAabb   = FAabb3;
    using FTransform = FTransform2_5D;

    [[nodiscard]] static constexpr FVec3d ToVec3d(const FVec3d& P) noexcept { return P; }
    [[nodiscard]] static constexpr FVec3d FromVec3d(const FVec3d& P) noexcept { return P; }
    [[nodiscard]] static constexpr FBox3d ToBox3d(const FBox3d& B) noexcept { return B; }
    [[nodiscard]] static constexpr FBox3d FromBox3d(const FBox3d& B) noexcept { return B; }

    [[nodiscard]] static FTransform2_5D ComposeTransform(const FTransform2_5D& Parent, const FTransform2_5D& Local) noexcept
    {
        const float C = std::cos(Parent.YawRad);
        const float S = std::sin(Parent.YawRad);
        const double Sx = Local.PlanarPosition.X * static_cast<double>(Parent.Scale.X);
        const double Sy = Local.PlanarPosition.Y * static_cast<double>(Parent.Scale.Y);
        FTransform2_5D Out{};
        Out.PlanarPosition = { Parent.PlanarPosition.X + Sx * C - Sy * S,
                               Parent.PlanarPosition.Y + Sx * S + Sy * C };
        Out.Elevation      = Parent.Elevation + Local.Elevation * static_cast<double>(Parent.Scale.Z);
        Out.YawRad         = Parent.YawRad + Local.YawRad;
        Out.Scale          = { Parent.Scale.X * Local.Scale.X,
                               Parent.Scale.Y * Local.Scale.Y,
                               Parent.Scale.Z * Local.Scale.Z };
        Out.FloorLayer     = Parent.FloorLayer + Local.FloorLayer;
        Out.SortOrder      = Parent.SortOrder + Local.SortOrder;
        return Out;
    }
};

template <>
struct TSpaceTraits<ESpaceDimType::Space3D>
{
    static constexpr ESpaceDimType           Dimension           = ESpaceDimType::Space3D;
    static constexpr EPartitionAxisPlaneType DefaultAxisPlane    = EPartitionAxisPlaneType::XZ_Horizontal;
    static constexpr ERebaseAxisMaskType     DefaultRebaseAxes   = ERebaseAxisMaskType::XYZ;
    static constexpr std::uint32_t           AxisCount           = 3;

    using FAbsPos    = FVec3d;
    using FRelPos    = FVec3;
    using FAbsBox    = FBox3d;
    using FRelAabb   = FAabb3;
    using FTransform = FTransform3D;

    [[nodiscard]] static constexpr FVec3d ToVec3d(const FVec3d& P) noexcept { return P; }
    [[nodiscard]] static constexpr FVec3d FromVec3d(const FVec3d& P) noexcept { return P; }
    [[nodiscard]] static constexpr FBox3d ToBox3d(const FBox3d& B) noexcept { return B; }
    [[nodiscard]] static constexpr FBox3d FromBox3d(const FBox3d& B) noexcept { return B; }

    [[nodiscard]] static FTransform3D ComposeTransform(const FTransform3D& Parent, const FTransform3D& Local) noexcept
    {
        const FVec3d ScaledLocal{
            Local.Position.X * static_cast<double>(Parent.Scale.X),
            Local.Position.Y * static_cast<double>(Parent.Scale.Y),
            Local.Position.Z * static_cast<double>(Parent.Scale.Z)
        };
        FTransform3D Out{};
        Out.Position = Parent.Position + Parent.Rotation.RotateVector(ScaledLocal);
        Out.Rotation = (Parent.Rotation * Local.Rotation).Normalized();
        Out.Scale    = { Parent.Scale.X * Local.Scale.X,
                         Parent.Scale.Y * Local.Scale.Y,
                         Parent.Scale.Z * Local.Scale.Z };
        return Out;
    }
};

} // namespace Maho
