// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <cstdint>

namespace Maho::WorldPartitionDetail
{

class CWorldOriginTracker
{
public:
    void Reset();
    void Configure(ELwcPolicyType Policy, ERebaseAxisMaskType RebaseAxes,
        double TileSize, double RebaseThreshold, double InSnapCellSize = 256.0);
    [[nodiscard]] bool Update(const FVec3d& FocusWorldPos);
    [[nodiscard]] FWorldOriginState GetState() const noexcept { return State; }
    void SetOrigin(const FVec3d& Origin) noexcept;

private:
    FWorldOriginState State{};
    double            SnapCellSize = 256.0;
};

} // namespace Maho::WorldPartitionDetail
