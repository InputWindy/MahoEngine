// Copyright (c) 2026 Maho Engine contributors.
#include <AnimationFeature/MotionPlayback.h>
#include "MotionFeatures.h"

namespace Maho
{
EMotionResult FMotionPlayback::Update(const IMotionDatabase& Database, const FAnimationFeature& Animation,
    IECSRegistry& Registry, FEntity Entity, const FMotionIntent& Intent, FMotionMatch& Out) noexcept
try
{
    const auto* C = Registry.GetComponentConst<FAnimationComponent>(Entity);
    const auto* World = Animation.GetWorld();
    if (!World || !C || World->GetDimension() != Database.GetDimension()
        || C->BoneCount != Database.GetBoneCount() || !C->BoneCount
        || !std::isfinite(C->BlendSeconds) || C->BlendSeconds < 0)
    {
        Reset();
        return EMotionResult::Invalid;
    }
    Local.resize(C->BoneCount);
    Model.resize(C->BoneCount);
    if (!Animation.CopyPose(Entity, Local, Model))
    {
        Reset();
        return EMotionResult::Invalid;
    }
    // Play cannot start a second positive transition before a fade finishes.
    if (C->bPaused || C->BlendAlpha < 1 || C->Rate <= 0)
    {
        Reset();
        return EMotionResult::Held;
    }
    const bool Continuous = PreviousEntity == Entity && PreviousClip == C->Clip && PreviousRequest == C->Request
        && PreviousStart == C->StartSeconds && PreviousLoop == C->bLoop
        && C->TimeSeconds > PreviousSeconds && Previous.size() == Model.size();
    const double Interval = Continuous ? C->TimeSeconds - PreviousSeconds : 0;
    Pose.resize(Database.GetBones().size());
    if (!MotionDetail::Project(Database.GetBones(), Local, Model, Previous, Interval, Pose))
    {
        Reset();
        return EMotionResult::Invalid;
    }
    PreviousEntity = Entity;
    PreviousClip = C->Clip;
    PreviousRequest = C->Request;
    PreviousSeconds = C->TimeSeconds;
    PreviousStart = C->StartSeconds;
    PreviousLoop = C->bLoop;
    Previous.swap(Model);

    FMotionQuery Query{Pose, Intent, C->Clip, C->TimeSeconds, C->bFinished};
    auto& W = Query.Intent.Weights;
    if (!Continuous && W.Velocity > 0 && std::isfinite(W.Velocity))
    {
        // Discontinuities (including loop wraps) are not measured motion.
        W.Velocity = 0;
        if (!W.Position && !W.Rotation && (Database.GetHorizons().empty() || (!W.Trajectory && !W.Facing)))
        {
            return EMotionResult::Held;
        }
    }
    FMotionMatch Match{};
    const auto Result = Database.Find(Query, Match);
    if (Result == EMotionResult::Selected)
    {
        if (!Match.Clip.IsValid() || !std::isfinite(Match.Seconds) || Match.Seconds < 0 || C->Request == UINT32_MAX)
        {
            return EMotionResult::Invalid;
        }
        auto* Next = Registry.GetComponent<FAnimationComponent>(Entity);
        if (!Next) { return EMotionResult::Invalid; }
        Next->Clip = Match.Clip;
        Next->StartSeconds = Match.Seconds;
        Next->bLoop = Match.bLoop;
        ++Next->Request;
        Reset();
    }
    if (Result == EMotionResult::Selected || Result == EMotionResult::Continue) { Out = Match; }
    return Result;
}
catch (...)
{
    Reset();
    return EMotionResult::Invalid;
}
} // namespace Maho
