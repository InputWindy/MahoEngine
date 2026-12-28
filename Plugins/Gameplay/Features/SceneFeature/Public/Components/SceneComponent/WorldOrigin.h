// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Math/SpaceTraits.h>
#include <cstdint>
#include <type_traits>

namespace Maho
{

inline constexpr double KDefaultLwcTileSize          = 16384.0;
inline constexpr double KDefaultLwcMaxRelativeOffset = 8192.0;

/// Published only by Scene. Other features may take read-only views under
/// the FWorldOriginState access token. Change the policy via its tracker.
struct FWorldOriginState
{
    FVec3d              Origin{};
    ELwcPolicyType      Policy          = ELwcPolicyType::Disabled;
    ERebaseAxisMaskType RebaseAxes      = ERebaseAxisMaskType::XYZ;
    double              TileSize        = KDefaultLwcTileSize;
    double              RebaseThreshold = KDefaultLwcMaxRelativeOffset * 0.5;
    double              SnapCellSize    = 256.0;
    std::uint64_t       RebaseCount     = 0;

    [[nodiscard]] constexpr bool operator==(const FWorldOriginState&) const noexcept = default;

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

struct FWorldOriginRebaseEvent
{
    std::uint64_t Sequence    = 0;
    FVec3d        OldOrigin{};
    FVec3d        NewOrigin{};
    FVec3d        Delta{};
    FVec3d        Focus{};
    std::uint64_t RebaseCount = 0;
};

static_assert(std::is_trivially_copyable_v<FWorldOriginState>,
    "FWorldOriginState must stay trivially copyable");

} // namespace Maho
