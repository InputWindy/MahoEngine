// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Animation/IAnimation.h>
#include <IK/IKTypes.h>

#include <memory>
#include <span>

namespace Maho
{
struct FIKInput
{
    std::span<const std::int32_t> Parents;
    std::span<const FAnimBonePose> Local;
    FIKGoal Goal{};
    ESpaceDimType Dimension = ESpaceDimType::Space3D;
};

/// Driver-serialized, one reusable workspace per solver. Parent indices
/// precede children (-1 for roots). TwoBone requires exactly two links.
/// Chain accepts one or more. The root stays fixed. The solver only changes
/// joint rotations and recomposes the entire hierarchy, including branches.
/// Uniform positive scale on rotating joints and their ancestors is required
/// (XY uniform in 2D). Non-3D chains and goals lie in one XY plane.
class IIKSolver
{
public:
    virtual ~IIKSolver() = default;
    /// Both output spans must cover the skeleton. Local may alias Input.Local.
    /// Invalid data, degenerate links and allocation failure return false with
    /// all outputs untouched. Unreachable goals are successful clamped solves.
    [[nodiscard]] virtual bool Solve(const FIKInput& Input, std::span<FAnimBonePose> Local,
        std::span<FMat4> Model, FIKResult& Result) noexcept = 0;
};

/// Pick the factory implementation at link time. Allocation may throw.
[[nodiscard]] std::unique_ptr<IIKSolver> CreateIKSolver();
} // namespace Maho
