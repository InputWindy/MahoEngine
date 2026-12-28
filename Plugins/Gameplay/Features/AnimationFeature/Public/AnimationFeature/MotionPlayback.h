// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <AnimationFeature/AnimationFeature.h>
#include <AnimationFeature/MotionMatching.h>

#include <vector>

namespace Maho
{
/// One reusable history per actor. Driver-only after a successful animation tick,
/// with ECS access synchronized. Use the same clip IDs and descriptions as the
/// database, registered for the entire playback. Do not edit playback outputs.
class FMotionPlayback
{
public:
    /// Selected writes the next request, Continue keeps advancing. Held covers pause,
    /// an unfinished fade or waiting for a velocity-only query's second observation.
    /// All other outcomes leave Out and the animation component unchanged.
    [[nodiscard]] EMotionResult Update(const IMotionDatabase& Database, const FAnimationFeature& Animation,
        IECSRegistry& Registry, FEntity Entity, const FMotionIntent& Intent, FMotionMatch& Out) noexcept;

    /// Reset after skipped playback lifetimes, replacing clip data or reloading ECS.
    /// Different live entities and worlds have distinct full handles.
    void Reset() noexcept { PreviousEntity = {}; }

private:
    FEntity PreviousEntity{};
    FAssetGuid PreviousClip{};
    std::uint32_t PreviousRequest = 0;
    double PreviousSeconds = 0;
    double PreviousStart = 0;
    bool PreviousLoop = false;
    std::vector<FAnimBonePose> Local;
    std::vector<FMat4> Model, Previous;
    std::vector<FMotionJoint> Pose;
};
} // namespace Maho
