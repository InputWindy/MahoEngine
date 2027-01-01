// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <AnimationFeature/AnimationFeature.h>
#include <AnimationFeature/MotionMatching.h>

#include <vector>

namespace Maho
{
/// One reusable history per actor. Driver-only after a successful animation tick,
/// with ECS access synchronized. Use the same clip IDs and descriptions as the
/// database. Keep selected clips registered until playback releases them.
/// Missing or incompatible targets return Invalid without issuing a request.
class FMotionPlayback
{
public:
    /// Selected writes the next request, Continue keeps advancing. Held covers pause,
    /// an unfinished fade or waiting for a velocity-only query's second observation.
    /// All other outcomes leave Out and the animation component unchanged.
    [[nodiscard]] EMotionResult Update(const IMotionDatabase& Database, const FAnimationFeature& Animation,
        IECSRegistry& Registry, FEntity Entity, const FMotionIntent& Intent, FMotionMatch& Out) noexcept;

    /// Reset after unobserved clock discontinuities, replacing clip data or
    /// reloading ECS. Partition retirement replaces the tracked instance.
    void Reset() noexcept { PreviousEntity = {}; RetryInterval = 0; }

private:
    FEntity PreviousEntity{};
    FAnimInstanceHandle PreviousInstance{};
    FAssetGuid PreviousClip{};
    std::uint32_t PreviousRequest = 0;
    double PreviousSeconds = 0;
    double PreviousStart = 0;
    double RetryInterval = 0;
    std::uint64_t RetryRevision = 0;
    bool PreviousLoop = false;
    std::vector<FAnimBonePose> Local;
    std::vector<FMat4> Model, Previous;
    std::vector<FMotionJoint> Pose;
};
} // namespace Maho
