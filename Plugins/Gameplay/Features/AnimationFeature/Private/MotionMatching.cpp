// Copyright (c) 2026 Maho Engine contributors.
#include "MotionFeatures.h"
#include <Core/Diagnostics/Fatal.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace Maho
{
namespace
{
using namespace MotionDetail;
constexpr std::size_t MaxSamples = 1u << 20;
constexpr std::size_t MaxFeatures = 1u << 23;

struct FRange
{
    FAssetGuid Id;
    std::uint64_t Tags;
    double Duration;
    double Step;
    std::size_t First;
    std::size_t Count;
    bool Loop;
};

struct FRoot
{
    FVec3 Position;
    FQuat Rotation;
};

FRoot Compose(const FRoot& A, const FRoot& B) noexcept
{
    return {A.Position + A.Rotation.RotateVector(B.Position), (A.Rotation * B.Rotation).Normalized()};
}

struct FSampler
{
    IAnimationWorld& World;
    FAnimInstanceHandle Instance;
    std::vector<FAnimBonePose> Local;
    std::vector<FMat4> Model, Previous;

    FSampler(IAnimationWorld& W, std::size_t Size) : World(W), Local(Size), Model(Size), Previous(Size) {}

    bool RootAt(double Time, FRoot& Out)
    {
        if (!World.Seek(Instance, Time) || !World.CopyPose(Instance, Local)) { return false; }
        Out = {Local[0].Position, Local[0].Rotation};
        return Out.Position.IsFinite() && ValidDirection(Out.Rotation.LengthSq());
    }

    bool Future(const FRange& Range, const FRoot& Cycle, double Time, FRoot& Out)
    {
        if (Time <= Range.Duration || !Range.Loop) { return RootAt(std::min(Time, Range.Duration), Out); }
        // Unroll root motion across the seam, including turning cycles. Sampling the
        // wrapped time alone would report a backwards jump to the starting position.
        const double Repeats = std::floor(Time / Range.Duration);
        if (Repeats > UINT32_MAX || !RootAt(std::fmod(Time, Range.Duration), Out)) { return false; }
        auto Power = Cycle;
        for (auto N = static_cast<std::uint32_t>(Repeats); N; N >>= 1)
        {
            if (N & 1u) { Out = Compose(Power, Out); }
            if (N > 1) { Power = Compose(Power, Power); }
        }
        return true;
    }
};

double Square(double V) noexcept { return V * V; }
double Distance(const FVec3& A, const FVec3& B) noexcept
{
    return Square(double(A.X) - B.X) + Square(double(A.Y) - B.Y) + Square(double(A.Z) - B.Z);
}

double RotationCost(const FQuat& A, const FQuat& B) noexcept
{
    const double Sign = A.Dot(B) < 0 ? -1.0 : 1.0;
    return Square(A.X - Sign * B.X) + Square(A.Y - Sign * B.Y)
         + Square(A.Z - Sign * B.Z) + Square(A.W - Sign * B.W);
}

class FMotionDatabase final : public IMotionDatabase
{
    ESpaceDimType Dimension{};
    FAssetGuid Skeleton{};
    std::size_t BoneCount = 0;
    std::vector<FMotionBone> Bones;
    std::vector<float> Horizons;
    std::vector<FRange> Ranges;
    std::vector<FMotionJoint> Joints;
    std::vector<FMotionTrajectoryPoint> Points;
    std::vector<FMotionSample> Samples;

    bool Accept(const FMotionQuery& Q) const noexcept
    {
        const auto& I = Q.Intent;
        const auto& W = I.Weights;
        for (const auto V : {W.Position, W.Velocity, W.Rotation, W.Trajectory, W.Facing,
            I.SwitchCost, I.JumpCost, I.MinimumGain})
        {
            if (!std::isfinite(V) || V < 0) { return false; }
        }
        const bool UsePose = W.Position || W.Velocity || W.Rotation;
        const bool UsePath = !Horizons.empty() && (W.Trajectory || W.Facing);
        if ((!UsePose && !UsePath) || (I.RequiredTags & I.ForbiddenTags)
            || !std::isfinite(Q.CurrentSeconds) || Q.CurrentSeconds < 0
            || ((UsePose || !Q.Pose.empty()) && Q.Pose.size() != Bones.size())
            || ((UsePath || !I.Trajectory.empty()) && I.Trajectory.size() != Horizons.size())) { return false; }
        for (const auto& Joint : Q.Pose) { if (!Valid(Joint)) { return false; } }
        for (const auto& P : I.Trajectory) { if (!Valid(P)) { return false; } }
        return true;
    }

    double Cost(const FMotionQuery& Q, const FMotionSample& S, double Sum, double Limit) const noexcept
    {
        const auto& W = Q.Intent.Weights;
        for (std::size_t I = 0; I < Q.Intent.Trajectory.size() && Sum < Limit; ++I)
        {
            const auto& A = Q.Intent.Trajectory[I];
            const auto& B = S.Trajectory[I];
            Sum += W.Trajectory * Distance(A.Position, B.Position) + W.Facing * Distance(A.Facing, B.Facing);
        }
        for (std::size_t I = 0; I < Q.Pose.size() && Sum < Limit; ++I)
        {
            const auto& A = Q.Pose[I];
            const auto& B = S.Pose[I];
            Sum += Bones[I].Weight * (W.Position * Distance(A.Position, B.Position)
                + W.Velocity * Distance(A.Velocity, B.Velocity) + W.Rotation * RotationCost(A.Rotation, B.Rotation));
        }
        return Sum;
    }

    bool SampleClip(FSampler& Sampler, const FMotionClip& Clip)
    {
        auto& World = Sampler.World;
        const auto Handle = World.RegisterClip(Clip.Animation);
        if (!Handle.IsValid()) { return false; }
        Sampler.Instance = World.CreateInstance(Handle, {.bLoop = false});
        if (!Sampler.Instance.IsValid()) { return false; }

        const double Duration = Clip.Animation.DurationSeconds;
        const auto& Range = Ranges.back();
        FRoot First, Last;
        if (!Sampler.RootAt(0, First) || !Sampler.RootAt(Duration, Last)) { return false; }
        const auto Turn = (Last.Rotation * First.Rotation.Conjugate()).Normalized();
        const FRoot Cycle{Last.Position - Turn.RotateVector(First.Position), Turn};
        if (!World.Seek(Sampler.Instance, Range.Step)
            || !World.CopyPose(Sampler.Instance, {}, Sampler.Previous)) { return false; }
        for (std::size_t I = 0; I < Range.Count; ++I)
        {
            const double Time = !Range.Loop && I + 1 == Range.Count ? Duration : I * Range.Step;
            if (!World.Seek(Sampler.Instance, Time)
                || !World.CopyPose(Sampler.Instance, Sampler.Local, Sampler.Model)) { return false; }
            auto Pose = std::span(Joints).subspan(Samples.size() * Bones.size(), Bones.size());
            if (!Project(Bones, Sampler.Local, Sampler.Model, Sampler.Previous,
                I ? Range.Step : -Range.Step, Pose)) { return false; }
            Sampler.Previous.swap(Sampler.Model);
            const auto Origin = Sampler.Local[0].Position;
            const auto Inverse = Sampler.Local[0].Rotation.Conjugate();
            auto Path = std::span(Points).subspan(Samples.size() * Horizons.size(), Horizons.size());
            for (std::size_t J = 0; J < Horizons.size(); ++J)
            {
                FRoot Future;
                if (!Sampler.Future(Range, Cycle, Time + Horizons[J], Future)) { return false; }
                Path[J] = {Inverse.RotateVector(Future.Position - Origin),
                    Inverse.RotateVector(Future.Rotation.RotateVector(FVec3{1, 0, 0}))};
                if (!Valid(Path[J])) { return false; }
            }
            Samples.push_back({Clip.Id, Time, Clip.Tags, Clip.bLoop, Pose, Path});
        }
        return World.DestroyInstance(Sampler.Instance) && World.UnregisterClip(Handle);
    }

public:
    bool Build(IAnimationWorld& World, const FMotionBuildDesc& Desc)
    {
        if (Desc.Clips.empty() || Desc.Clips.size() > MaxSamples || Desc.Bones.empty()
            || Desc.Bones.size() > MaxFeatures || Desc.Horizons.size() > MaxFeatures
            || !std::isfinite(Desc.SampleInterval) || Desc.SampleInterval <= 0) { return false; }
        Dimension = Desc.Dimension;
        const auto& Rig = Desc.Clips.front().Animation;
        Skeleton = Rig.SkeletonGuid;
        BoneCount = Rig.Skeleton.size();
        if (!Skeleton.IsValid() || !BoneCount || BoneCount > MaxFeatures || Rig.Skeleton[0].ParentIndex != -1)
        {
            return false;
        }
        for (std::size_t I = 1; I < BoneCount; ++I) { if (Rig.Skeleton[I].ParentIndex < 0) { return false; } }
        std::vector<bool> Seen(BoneCount);
        for (const auto& Bone : Desc.Bones)
        {
            if (Bone.Index >= BoneCount || Seen[Bone.Index] || !std::isfinite(Bone.Weight) || Bone.Weight <= 0)
            {
                return false;
            }
            Seen[Bone.Index] = true;
            Bones.push_back(Bone);
        }
        for (const auto Time : Desc.Horizons)
        {
            if (!std::isfinite(Time) || Time <= 0 || (!Horizons.empty() && Time <= Horizons.back())) { return false; }
            Horizons.push_back(Time);
        }
        std::vector<const FMotionClip*> Ordered;
        std::size_t Total = 0;
        for (const auto& C : Desc.Clips)
        {
            const auto& A = C.Animation;
            if (!C.Id.IsValid() || A.SkeletonGuid != Skeleton || A.Skeleton.size() != BoneCount
                || A.Sprites.empty() != Rig.Sprites.empty() || !std::isfinite(A.DurationSeconds)
                || A.DurationSeconds <= 0) { return false; }
            for (std::size_t I = 0; I < BoneCount; ++I)
            {
                if (A.Skeleton[I].ParentIndex != Rig.Skeleton[I].ParentIndex
                    || A.Skeleton[I].Name != Rig.Skeleton[I].Name) { return false; }
            }
            const auto Steps = std::ceil(A.DurationSeconds / Desc.SampleInterval);
            if (!(Steps >= 1 && Steps <= MaxSamples)) { return false; }
            Total += static_cast<std::size_t>(Steps) + (C.bLoop ? 0u : 1u);
            if (Total > MaxSamples || Total > MaxFeatures / (Bones.size() + Horizons.size())) { return false; }
            Ordered.push_back(&C);
        }
        std::sort(Ordered.begin(), Ordered.end(), [](auto* A, auto* B) { return A->Id < B->Id; });
        Samples.reserve(Total);
        Joints.resize(Total * Bones.size());
        Points.resize(Total * Horizons.size());
        FSampler Sampler(World, BoneCount);
        for (const auto* C : Ordered)
        {
            if (!Ranges.empty() && Ranges.back().Id == C->Id) { return false; }
            const double Duration = C->Animation.DurationSeconds;
            const auto Steps = static_cast<std::size_t>(std::ceil(Duration / Desc.SampleInterval));
            Ranges.push_back({C->Id, C->Tags, Duration, Duration / Steps, Samples.size(),
                Steps + (C->bLoop ? 0u : 1u), C->bLoop});
            if (!SampleClip(Sampler, *C)) { return false; }
        }
        return true;
    }

    ESpaceDimType GetDimension() const noexcept override { return Dimension; }
    FAssetGuid GetSkeletonGuid() const noexcept override { return Skeleton; }
    std::size_t GetBoneCount() const noexcept override { return BoneCount; }
    std::span<const FMotionBone> GetBones() const noexcept override { return Bones; }
    std::span<const float> GetHorizons() const noexcept override { return Horizons; }
    std::size_t GetSampleCount() const noexcept override { return Samples.size(); }
    FMotionSample GetSample(std::size_t Index) const noexcept override
    {
        return Index < Samples.size() ? Samples[Index] : FMotionSample{};
    }

    EMotionResult Find(const FMotionQuery& Query, FMotionMatch& Out) const noexcept override
    {
        if (!Accept(Query)) { return EMotionResult::Invalid; }
        const auto& Intent = Query.Intent;
        const auto Allowed = [&](const FRange& R)
        {
            return (R.Tags & Intent.RequiredTags) == Intent.RequiredTags && !(R.Tags & Intent.ForbiddenTags);
        };
        FMotionMatch Best{}, Continue{};
        Best.Cost = std::numeric_limits<double>::infinity();
        std::size_t Natural = Samples.size();
        if (Query.CurrentClip.IsValid())
        {
            const auto It = std::lower_bound(Ranges.begin(), Ranges.end(), Query.CurrentClip,
                [](const FRange& R, FAssetGuid Id) { return R.Id < Id; });
            if (It == Ranges.end() || It->Id != Query.CurrentClip || Query.CurrentSeconds > It->Duration
                || (Query.bFinished && (It->Loop || Query.CurrentSeconds != It->Duration)))
            {
                return EMotionResult::Invalid;
            }
            if (Allowed(*It))
            {
                // Compare distances to the actual samples. Rounding the quotient
                // first can put an exact midpoint on the wrong side of the tie.
                const auto Steps = It->Count - (It->Loop ? 0u : 1u);
                const auto Left = std::min(static_cast<std::size_t>(Query.CurrentSeconds / It->Step), Steps - 1);
                Natural = It->First + Left;
                const double RightTime = Left + 1 == Steps ? It->Duration : Samples[Natural + 1].Seconds;
                if (RightTime - Query.CurrentSeconds <= Query.CurrentSeconds - Samples[Natural].Seconds)
                {
                    Natural = Left + 1 == It->Count ? It->First : Natural + 1;
                }
                const auto& S = Samples[Natural];
                Continue = {S.Clip, S.Seconds, Cost(Query, S, 0, Best.Cost), S.bLoop};
                // Every remaining term is nonnegative. Equality always favors playback.
                const double LowerBound = std::min(Intent.JumpCost, Intent.SwitchCost);
                if (Continue.Cost <= LowerBound + Intent.MinimumGain)
                {
                    Out = Continue;
                    return EMotionResult::Continue;
                }
                Best.Cost = Continue.Cost;
            }
        }
        else if (Query.CurrentSeconds != 0 || Query.bFinished) { return EMotionResult::Invalid; }

        for (const auto& Range : Ranges)
        {
            if (!Allowed(Range)) { continue; }
            const bool Current = Query.CurrentClip == Range.Id;
            const double Penalty = Current ? Intent.JumpCost : (Query.CurrentClip.IsValid() ? Intent.SwitchCost : 0);
            if (Penalty >= Best.Cost || (Continue.Clip.IsValid() && Penalty + Intent.MinimumGain >= Continue.Cost))
            {
                continue;
            }
            // A terminal one-shot sample may preserve playback but cannot start a new request.
            const auto End = Range.First + Range.Count - (Range.Loop ? 0u : 1u);
            for (std::size_t I = Range.First; I < End; ++I)
            {
                if (I == Natural) { continue; }
                const auto& S = Samples[I];
                const double Score = Cost(Query, S, Penalty, Best.Cost);
                if (Score < Best.Cost) { Best = {S.Clip, S.Seconds, Score, S.bLoop}; }
            }
        }
        if (Continue.Clip.IsValid() && Continue.Cost <= Best.Cost + Intent.MinimumGain)
        {
            Out = Continue;
            return EMotionResult::Continue;
        }
        if (!Best.Clip.IsValid()) { return EMotionResult::NoMatch; }
        Out = Best;
        return EMotionResult::Selected;
    }
};
} // namespace

std::unique_ptr<IMotionDatabase> BuildMotionDatabase(IAnimationService& Service, const FMotionBuildDesc& Desc) noexcept
try
{
    auto Destroy = [&Service](IAnimationWorld* World) noexcept
    {
        if (!Service.DestroyWorld(World)) { ReportError("Motion sampling world destruction failed"); }
    };
    std::unique_ptr<IAnimationWorld, decltype(Destroy)> World(
        Service.CreateWorld({Desc.Dimension, 1, "MotionMatching"}), Destroy);
    if (!World) { return {}; }
    auto Data = std::make_unique<FMotionDatabase>();
    if (!Data->Build(*World, Desc)) { return {}; }
    return Data;
}
catch (...) { return {}; }
} // namespace Maho
