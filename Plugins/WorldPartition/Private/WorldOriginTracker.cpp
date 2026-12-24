// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "WorldOriginTracker.h"

#include <cmath>

namespace Maho::WorldPartitionDetail
{
namespace
{

[[nodiscard]] bool IsUsableTileSize(double TileSize) noexcept
{
    return std::isfinite(TileSize) && TileSize >= 64.0;
}

[[nodiscard]] double SnapComponent(double Value, double Snap) noexcept
{
    if (!(Snap > 0.0) || !std::isfinite(Value))
    {
        return Value;
    }
    return std::floor(Value / Snap) * Snap;
}

} // namespace

void CWorldOriginTracker::Reset()
{
    State        = FWorldOriginState{};
    SnapCellSize = 256.0;
}

void CWorldOriginTracker::Configure(ELwcPolicyType Policy, ERebaseAxisMaskType RebaseAxes,
    double TileSize, double RebaseThreshold, double InSnapCellSize)
{
    State.Policy     = Policy;
    State.RebaseAxes = RebaseAxes;
    if (IsUsableTileSize(TileSize))
    {
        State.TileSize = TileSize;
    }
    if (std::isfinite(RebaseThreshold) && RebaseThreshold >= 0.0)
    {
        State.RebaseThreshold = RebaseThreshold;
    }
    if (std::isfinite(InSnapCellSize) && InSnapCellSize > 0.0)
    {
        SnapCellSize = InSnapCellSize;
    }
    if (State.Policy == ELwcPolicyType::Disabled)
    {
        State.Origin = FVec3d{};
    }
}

bool CWorldOriginTracker::Update(const FVec3d& FocusWorldPos)
{
    if (State.Policy == ELwcPolicyType::Disabled || State.RebaseAxes == ERebaseAxisMaskType::None
        || !FocusWorldPos.IsFinite())
    {
        return false;
    }

    const double Limit = (State.RebaseThreshold > 0.0) ? State.RebaseThreshold : 0.0;
    const bool bRx = HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::X);
    const bool bRy = HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::Y);
    const bool bRz = HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::Z);

    const bool bExceedX = bRx && std::abs(FocusWorldPos.X - State.Origin.X) > Limit;
    const bool bExceedY = bRy && std::abs(FocusWorldPos.Y - State.Origin.Y) > Limit;
    const bool bExceedZ = bRz && std::abs(FocusWorldPos.Z - State.Origin.Z) > Limit;

    if (!bExceedX && !bExceedY && !bExceedZ)
    {
        return false;
    }

    FVec3d NewOrigin = State.Origin;
    if (bRx) { NewOrigin.X = SnapComponent(FocusWorldPos.X, SnapCellSize); }
    if (bRy) { NewOrigin.Y = SnapComponent(FocusWorldPos.Y, SnapCellSize); }
    if (bRz) { NewOrigin.Z = SnapComponent(FocusWorldPos.Z, SnapCellSize); }

    if (NewOrigin == State.Origin)
    {
        return false;
    }

    State.Origin = NewOrigin;
    ++State.RebaseCount;
    return true;
}

void CWorldOriginTracker::SetOrigin(const FVec3d& Origin) noexcept
{
    if (State.Policy == ELwcPolicyType::Disabled || !Origin.IsFinite())
    {
        return;
    }
    State.Origin = {
        HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::X) ? SnapComponent(Origin.X, SnapCellSize) : 0.0,
        HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::Y) ? SnapComponent(Origin.Y, SnapCellSize) : 0.0,
        HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::Z) ? SnapComponent(Origin.Z, SnapCellSize) : 0.0
    };
}

} // namespace Maho::WorldPartitionDetail
