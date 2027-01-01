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
    // The same bone count and clip ID can occur on an unrelated rig.
    // A partition can also restart playback without changing the entity.
    const auto Sample = Animation.GetSkinSample(Registry, Entity, Database.GetSkeletonGuid());
    if (!Sample.Instance.IsValid() || Sample.InverseBind.size() != C->BoneCount)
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
    const bool SamePlayback = PreviousEntity == Entity && PreviousInstance == Sample.Instance
        && PreviousClip == C->Clip && PreviousRequest == C->Request
        && PreviousStart == C->StartSeconds && PreviousLoop == C->bLoop
        && Model.size() == C->BoneCount;
    // A failed switch still observed a real pose. Reuse that pair only for
    // an identical observation. Otherwise slide the window by one sample.
    const bool Retry = SamePlayback && RetryInterval > 0 && PreviousSeconds == C->TimeSeconds
        && RetryRevision == Sample.Revision;
    const double Interval = Retry ? RetryInterval
        : SamePlayback && C->TimeSeconds > PreviousSeconds ? C->TimeSeconds - PreviousSeconds : 0;
    RetryInterval = 0;
    if (!Retry)
    {
        Previous.swap(Model);
        Local.resize(C->BoneCount);
        Model.resize(C->BoneCount);
        if (!Animation.CopyPose(Entity, Local, Model))
        {
            Reset();
            return EMotionResult::Invalid;
        }
        PreviousEntity = Entity;
        PreviousInstance = Sample.Instance;
        PreviousClip = C->Clip;
        PreviousRequest = C->Request;
        PreviousSeconds = C->TimeSeconds;
        PreviousStart = C->StartSeconds;
        PreviousLoop = C->bLoop;
    }
    Pose.resize(Database.GetBones().size());
    if (!MotionDetail::Project(Database.GetBones(), Local, Model, Previous, Interval, Pose))
    {
        Reset();
        return EMotionResult::Invalid;
    }

    FMotionQuery Query{Pose, Intent, C->Clip, C->TimeSeconds, C->bFinished};
    auto& W = Query.Intent.Weights;
    if (!Interval && W.Velocity > 0 && std::isfinite(W.Velocity))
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
        auto Candidate = *C;
        Candidate.Clip = Match.Clip;
        Candidate.StartSeconds = Match.Seconds;
        Candidate.bLoop = Match.bLoop;
        ++Candidate.Request;
        if (!Animation.CanSwitchClip(Entity, Candidate))
        {
            RetryInterval = Interval;
            RetryRevision = Sample.Revision;
            return EMotionResult::Invalid;
        }
        auto* Next = Registry.GetComponent<FAnimationComponent>(Entity);
        if (!Next) { return EMotionResult::Invalid; }
        Next->Clip = Candidate.Clip;
        Next->StartSeconds = Candidate.StartSeconds;
        Next->bLoop = Candidate.bLoop;
        Next->Request = Candidate.Request;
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
