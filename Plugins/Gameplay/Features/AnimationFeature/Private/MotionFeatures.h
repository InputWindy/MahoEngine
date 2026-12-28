// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <AnimationFeature/MotionMatching.h>
#include <cmath>

namespace Maho::MotionDetail
{
inline bool ValidDirection(float LengthSquared) noexcept
{
    return std::abs(LengthSquared - 1.0f) <= 1e-4f;
}

inline bool Valid(const FMotionJoint& Joint) noexcept
{
    return Joint.Position.IsFinite() && Joint.Velocity.IsFinite() && ValidDirection(Joint.Rotation.LengthSq());
}

inline bool Valid(const FMotionTrajectoryPoint& Point) noexcept
{
    return Point.Position.IsFinite() && ValidDirection(Point.Facing.LengthSq());
}

// Database construction and live readback project into exactly the same coordinates.
// A negative interval uses a forward difference for the first sample of a clip.
inline bool Project(std::span<const FMotionBone> Bones, std::span<const FAnimBonePose> Local,
    std::span<const FMat4> Model, std::span<const FMat4> Other, double Interval,
    std::span<FMotionJoint> Out) noexcept
{
    if (Local.empty() || Model.size() != Local.size() || Out.size() != Bones.size()
        || (Interval != 0 && Other.size() != Model.size()) || !ValidDirection(Local[0].Rotation.LengthSq()))
    {
        return false;
    }
    const auto Inverse = Local[0].Rotation.Conjugate();
    const auto Root = Model[0].Col(3).XYZ();
    for (std::size_t I = 0; I < Bones.size(); ++I)
    {
        const auto B = Bones[I].Index;
        if (B >= Model.size()) { return false; }
        const auto Position = Model[B].Col(3).XYZ();
        const auto Delta = Interval == 0 ? FVec3{} : Position - Other[B].Col(3).XYZ();
        const auto Velocity = Interval == 0 ? FVec3{} : Delta / static_cast<float>(Interval);
        Out[I] = {Inverse.RotateVector(Position - Root), Inverse.RotateVector(Velocity), Local[B].Rotation};
        if (!Valid(Out[I])) { return false; }
    }
    return true;
}
} // namespace Maho::MotionDetail
