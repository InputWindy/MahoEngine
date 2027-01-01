// Copyright (c) 2026 Maho Engine contributors.
#include <AnimationFeature/MotionMatching.h>
#if defined(MAHO_TEST_MOTION_GAMEPLAY)
#include <AnimationFeature/MotionPlayback.h>
#include <GameplayFramework/GameplayFramework.h>
#endif
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

namespace
{
using namespace Maho;
using E = EMotionResult;
constexpr FAssetGuid Walk{1, 1}, Run{1, 2}, Rig{1, 3};
constexpr FMotionBone Bones[]{{0, 1}, {1, 2}};
constexpr float Horizons[]{0.5f};
constexpr auto D2 = ESpaceDimType::Space2D, D25 = ESpaceDimType::Space2_5D, D3 = ESpaceDimType::Space3D;
constexpr float Bad = std::numeric_limits<float>::quiet_NaN();
#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "MotionMatching line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

struct FSource
{
    std::array<FSkeletonBoneDesc, 2> Skeleton{};
    std::array<FAnimationChannelData, 2> Tracks{};
    explicit FSource(float Speed)
    {
        Skeleton[0].Name = "Root";
        Skeleton[1].Name = "Foot";
        Skeleton[1].ParentIndex = 0;
        Tracks[0].BoneIndex = 0;
        Tracks[0].PositionKeys = {{0, {}}, {1, {Speed, 0, 0}}};
        Tracks[1].BoneIndex = 1;
        Tracks[1].PositionKeys = {{0, {}}, {0.5f, {0, 1, 0}}, {1, {}}};
    }
    FAnimClipDesc Desc() const { return {1, Skeleton, Tracks, {}, EAnimInterpolation::Linear, Rig}; }
};

std::unique_ptr<IMotionDatabase> Library(IAnimationService& Service, ESpaceDimType Dim)
{
    FSource Slow(1), Fast(2);
    const FMotionClip Clips[]{{Run, Fast.Desc(), 2}, {Walk, Slow.Desc(), 1}};
    return BuildMotionDatabase(Service, {Clips, Bones, Horizons, 0.25, Dim});
}

bool Search(IAnimationService& Service, ESpaceDimType Dim)
{
    // All source arrays are already destroyed. The clips were supplied in reverse order.
    const auto DB = Library(Service, Dim);
    CHECK(DB && DB->GetDimension() == Dim && DB->GetSkeletonGuid() == Rig && DB->GetBoneCount() == 2);
    CHECK(DB->GetSampleCount() == 8 && !DB->GetSample(8).Clip.IsValid() && !Service.GetWorldCount());
    const auto A = DB->GetSample(1);
    CHECK(A.Clip == Walk && A.Seconds == 0.25 && A.Pose[1].Position.Y == 0.5f);
    CHECK(A.Pose[0].Velocity.X == 1 && A.Pose[1].Velocity.Y == 2);
    CHECK(DB->GetSample(3).Trajectory[0].Position.X == 0.5f && DB->GetSample(3).Pose[1].Velocity.Y == -2);
    FMotionMatch M{};
    FMotionQuery Q{A.Pose, {A.Trajectory}};
    CHECK(DB->Find(Q, M) == E::Selected && M.Clip == Walk && M.Seconds == 0.25 && M.Cost == 0);
    Q.Intent.ForbiddenTags = 1;
    CHECK(DB->Find(Q, M) == E::Selected && M.Clip == Run && M.Seconds == 0.25);
    CHECK(M.Cost == 3.25); // 1 + 2 times the squared velocity error, plus 0.5^2.
    Q.Intent.ForbiddenTags = 0;
    Q.Intent.RequiredTags = 4;
    CHECK(DB->Find(Q, M) == E::NoMatch && M.Clip == Run && M.Cost == 3.25);
    Q.Intent.RequiredTags = 1;
    Q.Intent.Weights = {1, 0, 0, 0, 0};
    Q.Pose = DB->GetSample(2).Pose;
    Q.CurrentClip = Walk;
    Q.CurrentSeconds = 0.25;
    CHECK(DB->Find(Q, M) == E::Selected && M.Clip == Walk && M.Seconds == 0.5);
    Q.Intent.JumpCost = 0.5f;
    CHECK(DB->Find(Q, M) == E::Continue && M.Seconds == 0.25 && M.Cost == 0.5);

    FMotionTrajectoryPoint Goal{{0.76f, 0, 0}};
    Q = {{}, {std::span(&Goal, 1), {0, 0, 0, 1, 0}}, Walk, 0.94};
    CHECK(DB->Find(Q, M) == E::Selected && M.Clip == Run && M.Seconds == 0);
    Q.Intent.MinimumGain = 0.02f;
    CHECK(DB->Find(Q, M) == E::Continue && M.Clip == Walk && M.Seconds == 0);
    Q.Intent.MinimumGain = 0;
    Q.Intent.SwitchCost = 0.02f;
    CHECK(DB->Find(Q, M) == E::Continue && M.Clip == Walk);
    Q.Intent.SwitchCost = 0;
    Goal.Position.X = 0.75f;
    Q.CurrentClip = Run;
    CHECK(DB->Find(Q, M) == E::Continue && M.Clip == Run);
    Q.CurrentClip = {};
    Q.CurrentSeconds = 0;
    CHECK(DB->Find(Q, M) == E::Selected && M.Clip == Walk && M.Seconds == 0);
    // On this one-dimensional path the difference in squared errors equals
    // the displacement from the midpoint. The exact hysteresis boundary holds.
    Goal.Position.X = std::nextafter(0.75f, 1.0f);
    Q.CurrentClip = Walk;
    Q.Intent.MinimumGain = Goal.Position.X - 0.75f;
    CHECK(DB->Find(Q, M) == E::Continue && M.Clip == Walk);
    Q.Intent.MinimumGain = std::nextafter(Q.Intent.MinimumGain, 0.0f);
    CHECK(DB->Find(Q, M) == E::Selected && M.Clip == Run);
    Goal.Position.X = Bad;
    CHECK(DB->Find(Q, M) == E::Invalid && M.Clip == Run);
    Goal.Position.X = 0;
    Q.Intent.Weights.Trajectory = -1;
    CHECK(DB->Find(Q, M) == E::Invalid);
    Q.Intent.Weights.Trajectory = 0;
    CHECK(DB->Find(Q, M) == E::Invalid);
    Q.Intent.Weights.Trajectory = 1;
    Q.CurrentClip = Rig;
    CHECK(DB->Find(Q, M) == E::Invalid);
    Q.CurrentClip = Walk;
    Q.CurrentSeconds = 2;
    CHECK(DB->Find(Q, M) == E::Invalid);
    Q = {A.Pose.first(1), {A.Trajectory}};
    CHECK(DB->Find(Q, M) == E::Invalid && M.Clip == Run);
    return true;
}

bool Midpoints(IAnimationService& Service)
{
    FSource Still(0);
    const FMotionClip Clips[]{{Walk, Still.Desc()}, {Run, Still.Desc(), 0, false}};
    const auto DB = BuildMotionDatabase(Service, {Clips, Bones, Horizons, 0.02, D3});
    CHECK(DB && DB->GetSampleCount() == 101);
    const FMotionTrajectoryPoint Goal{};
    FMotionQuery Q{{}, {std::span(&Goal, 1), {0, 0, 0, 1, 0}}, Walk};
    FMotionMatch M;
    // 0.59 is equidistant from the stored samples, but 0.59 / 0.02 rounds below 29.5.
    for (const auto Id : {Walk, Run})
    {
        Q.CurrentClip = Id;
        for (const double Middle : {0.59, 0.99})
        {
            const double Before = Middle == 0.59 ? 0.58 : 0.98;
            const double After = Middle == 0.59 ? 0.60 : (Id == Walk ? 0.0 : 1.0);
            Q.CurrentSeconds = std::nextafter(Middle, 0.0);
            CHECK(DB->Find(Q, M) == E::Continue && M.Clip == Id && M.Seconds == Before);
            Q.CurrentSeconds = Middle;
            CHECK(DB->Find(Q, M) == E::Continue && M.Clip == Id && M.Seconds == After);
            Q.CurrentSeconds = std::nextafter(Middle, 1.0);
            CHECK(DB->Find(Q, M) == E::Continue && M.Clip == Id && M.Seconds == After);
        }
        Q.CurrentSeconds = 1;
        CHECK(DB->Find(Q, M) == E::Continue && M.Seconds == (Id == Walk ? 0.0 : 1.0));
    }
    return true;
}

bool Turns(IAnimationService& Service)
{
    FSource Slow(1);
    Slow.Tracks[0].RotationKeys = {{0, {0, 0, 0, 1}}, {1, {0, 0, 1, 0}}};
    const FMotionClip Clips[]{{Walk, Slow.Desc(), 1}, {Run, Slow.Desc(), 2, false}};
    constexpr float Times[]{1, 2, 3};
    const auto DB = BuildMotionDatabase(Service, {Clips, Bones, Times, 0.25, D3});
    CHECK(DB && DB->GetSampleCount() == 9);
    const auto A = DB->GetSample(0);
    CHECK(A.Trajectory[0].Position.X == 1 && A.Trajectory[0].Facing.X == -1);
    CHECK(A.Trajectory[1].Position.X == 0 && A.Trajectory[1].Facing.X == 1);
    CHECK(A.Trajectory[2].Position.X == 1 && A.Trajectory[2].Facing.X == -1);
    CHECK(DB->GetSample(4).Trajectory[1].Position.X == 1); // Non-looping clip clamps.
    auto Mid = DB->GetSample(2);
    std::array<FMotionJoint, 2> Pose{Mid.Pose[0], Mid.Pose[1]};
    Pose[0].Rotation.Z = -Pose[0].Rotation.Z;
    Pose[0].Rotation.W = -Pose[0].Rotation.W;
    FMotionMatch M{};
    FMotionQuery Q{Pose, {{}, {0, 0, 1, 0, 0}}};
    CHECK(DB->Find(Q, M) == E::Selected && M.Clip == Walk && M.Seconds == 0.5 && M.Cost == 0);
    Pose[0].Rotation = {0, 0, 0, 0};
    CHECK(DB->Find(Q, M) == E::Invalid && M.Seconds == 0.5);
    const auto End = DB->GetSample(8);
    Q = {End.Pose, {End.Trajectory, {}, 2}, Run, 1, true};
    CHECK(DB->Find(Q, M) == E::Continue && M.Seconds == 1 && !M.bLoop && M.Cost == 0);
    Q.CurrentClip = Walk;
    CHECK(DB->Find(Q, M) == E::Invalid);
    return true;
}

bool InvalidBuild(IAnimationService& Service)
{
    FSource Slow(1), Fast(2);
    FMotionClip Clips[]{{Walk, Slow.Desc(), 1}, {Run, Fast.Desc(), 2}};
    FMotionBuildDesc Desc{Clips, Bones, Horizons, 0.25, D3};
    const auto Rejected = [&] { return !BuildMotionDatabase(Service, Desc) && !Service.GetWorldCount(); };
    Desc.SampleInterval = 1e-20;
    CHECK(Rejected());
    Desc.SampleInterval = 0.25;
    Clips[1].Id = Walk;
    CHECK(Rejected());
    Clips[1].Id = Run;
    Clips[1].Animation.SkeletonGuid = Walk;
    CHECK(Rejected());
    Clips[1].Animation.SkeletonGuid = Rig;
    Fast.Skeleton[1].Name = "Other";
    CHECK(Rejected());
    Fast.Skeleton[1].Name = "Foot";
    Fast.Tracks[1].PositionKeys[1].Value[1] = Bad;
    CHECK(Rejected());
    Fast.Tracks[1].PositionKeys[1].Value[1] = 1;
    constexpr FMotionBone Duplicate[]{{1, 1}, {1, 2}};
    Desc.Bones = Duplicate;
    CHECK(Rejected());
    Desc.Bones = Bones;
    constexpr float Unordered[]{0.25f, 0.25f};
    Desc.Horizons = Unordered;
    CHECK(Rejected());
    Desc.Horizons = {};
    CHECK(BuildMotionDatabase(Service, Desc) && !Service.GetWorldCount());
    return true;
}

// Enumerate every walk/run sample analytically, without using the database's candidate
// spans, early-outs or cost implementation. Dyadic inputs permit exact comparisons.
bool Exhaustive(IAnimationService& Service)
{
    const auto DB = Library(Service, D3);
    CHECK(DB);
    const auto Sq = [](double V) { return V * V; };
    for (unsigned I = 0; I < 2048; ++I)
    {
        const auto Current = (I & 1) ? Walk : Run;
        const double Now = static_cast<double>((I * 5) % 4) * 0.25;
        const float X = static_cast<float>((I * 37) % 33) / 16;
        const float Y = static_cast<float>((I * 7) % 17) / 16;
        const float Rise = static_cast<float>((I * 13) % 9) / 2 - 2;
        const FMotionJoint Pose[]{{{}, {X, 0, 0}}, {{0, Y, 0}, {X, Rise, 0}}};
        const FMotionTrajectoryPoint Path[]{{{static_cast<float>((I * 11) % 21) / 16, 0, 0}}};
        FMotionIntent Intent{Path};
        Intent.SwitchCost = static_cast<float>((I * 11) % 7) / 4;
        Intent.JumpCost = static_cast<float>((I * 13) % 5) / 4;
        Intent.MinimumGain = static_cast<float>((I * 17) % 9) / 8;
        Intent.RequiredTags = (I / 5) % 4;
        Intent.Weights.Velocity = static_cast<float>(I % 3) / 2;
        FMotionMatch Best{}, Stay{}, Actual{};
        Best.Cost = std::numeric_limits<double>::infinity();
        for (const auto Id : {Walk, Run})
        {
            if ((Id.Low & Intent.RequiredTags) != Intent.RequiredTags) { continue; }
            const double Speed = static_cast<double>(Id.Low);
            for (const double Time : {0.0, 0.25, 0.50, 0.75})
            {
                const auto Height = 1 - std::abs(2 * Time - 1);
                const double Velocity = 3 * Sq(Speed - X) + 2 * Sq((Time <= 0.5 ? 2 : -2) - Rise);
                double Cost = 2 * Sq(Height - Y) + Intent.Weights.Velocity * Velocity
                    + Sq(0.5 * Speed - Path[0].Position.X);
                if (Id == Current && Time == Now) { Stay = {Id, Time, Cost, true}; }
                else
                {
                    Cost += Id == Current ? Intent.JumpCost : Intent.SwitchCost;
                    if (Cost < Best.Cost) { Best = {Id, Time, Cost, true}; }
                }
            }
        }
        const bool Hold = Stay.Clip.IsValid() && Stay.Cost <= Best.Cost + Intent.MinimumGain;
        const auto Expected = Hold ? Stay : Best;
        const auto Result = DB->Find({Pose, Intent, Current, Now}, Actual);
        if (!Expected.Clip.IsValid()) { CHECK(Result == E::NoMatch); continue; }
        CHECK(Result == (Hold ? E::Continue : E::Selected));
        CHECK(Actual.Clip == Expected.Clip && Actual.Seconds == Expected.Seconds && Actual.Cost == Expected.Cost);
    }
    return true;
}

bool Measure(IAnimationService& Service)
{
    using FClock = std::chrono::steady_clock;
    constexpr std::size_t Count = 128, Steps = 64, Rounds = 256;
    constexpr float PathTimes[]{0.125f, 0.375f};
    std::vector<FSource> Sources;
    std::vector<FMotionClip> Clips;
    Sources.reserve(Count);
    for (std::size_t I = 1; I <= Count; ++I)
    {
        const auto& Source = Sources.emplace_back(static_cast<float>(I) / 8);
        Clips.push_back({{5, I}, Source.Desc()});
    }
    const auto Begin = FClock::now();
    const auto DB = BuildMotionDatabase(Service, {Clips, Bones, PathTimes, 1.0 / Steps, D3});
    const auto Build = std::chrono::duration<double, std::milli>(FClock::now() - Begin).count();
    CHECK(DB && DB->GetSampleCount() == Count * Steps && !Service.GetWorldCount());
    std::array<double, Rounds> Times{}, Steady{};
    // The reference is the authored linear root motion and triangular foot track.
    // Expected poses do not use GetSample. A small trajectory offset avoids querying
    // an exact copy of the stored values. Speed and signed foot velocity disambiguate.
    for (std::size_t I = 0; I < Rounds; ++I)
    {
        const std::size_t Id = (I * 73) % Count + 1;
        const auto Speed = static_cast<float>(Id) / 8;
        const auto Time = static_cast<float>((I * 43 + I / Count) % Steps) / Steps;
        const float Height = 1 - std::abs(2 * Time - 1);
        const float Rise = Time <= 0.5f ? 2.0f : -2.0f;
        const FMotionJoint Pose[]{{{}, {Speed, 0, 0}}, {{0, Height, 0}, {Speed, Rise, 0}}};
        const FMotionTrajectoryPoint Path[]{{{Speed * PathTimes[0] + 0.0003f, 0, 0}},
            {{Speed * PathTimes[1], 0, 0}}};
        FMotionMatch Match{};
        const auto Start = FClock::now();
        const auto Result = DB->Find({Pose, {Path}}, Match);
        Times[I] = std::chrono::duration<double, std::micro>(FClock::now() - Start).count();
        CHECK(Result == E::Selected && Match.Clip.High == 5 && Match.Clip.Low == Id && Match.Seconds == Time);
        CHECK(Match.Cost > 0 && Match.Cost < 1e-6);
        FMotionQuery Moving{Pose, {Path}, Match.Clip, Time};
        Moving.Intent.MinimumGain = 1e-6f;
        const auto SteadyStart = FClock::now();
        for (int J = 0; J < 32; ++J) { CHECK(DB->Find(Moving, Match) == E::Continue); }
        Steady[I] = std::chrono::duration<double, std::micro>(FClock::now() - SteadyStart).count() / 32;
        CHECK(Match.Clip.Low == Id && Match.Seconds == Time);
    }
    std::sort(Times.begin(), Times.end());
    std::sort(Steady.begin(), Steady.end());
    std::printf("MotionMatching samples=%zu build_ms=%.3f analytic_hits=%zu/%zu search/steady us "
        "p50=%.2f/%.3f p95=%.2f/%.3f\n", DB->GetSampleCount(), Build, Rounds, Rounds, Times[127], Steady[127],
        Times[243], Steady[243]);
    return true;
}

#if defined(MAHO_TEST_MOTION_GAMEPLAY)
bool Streaming(IAnimationService& Service, bool Delayed)
{
    const auto DB = Library(Service, D3);
    TGameplayWorld<D3> Game;
    auto* Animation = Game.AddFeature<FAnimationFeature>(FAnimWorldDesc{.MaxInstances = 1});
    FSource Slow(1), Fast(2);
    CHECK(DB && Animation && Game.Initialize() && Animation->RegisterClip(Walk, Slow.Desc()));
    auto& R = Game.GetRegistry();
    const auto Actor = R.CreateEntityInPartition(7, FAnimationComponent{Walk});
    CHECK(Actor.IsValid());
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.125;
    const auto Step = [&] { ++Frame.FrameNumber; return Game.Tick(Frame) == EGameplayTickResult::Success; };
    const auto Read = [&]() -> const auto& { return *R.GetComponentConst<FAnimationComponent>(Actor); };
    FMotionPlayback Player;
    FMotionIntent Intent{{}, {0, 1, 0, 0, 0}, 1};
    FMotionMatch Match{};
    const auto Update = [&] { return Player.Update(*DB, *Animation, R, Actor, Intent, Match); };
    CHECK(Step() && Update() == E::Held);

    // No matching call while the partition sleeps. The same entity, clip,
    // request and increasing clock conceal a replaced playback instance.
    const auto Old = Animation->GetSkinSample(R, Actor, Rig).Instance;
    R.SetPartitionGroupActive(7, false);
    CHECK(Step() && !Animation->GetWorld()->GetInstanceCount());
    R.SetPartitionGroupActive(7, true);
    Frame.DeltaTime = 0.25;
    CHECK(Step() && Read().TimeSeconds == 0.25);
    CHECK(Old.IsValid() && Animation->GetSkinSample(R, Actor, Rig).Instance != Old);
    CHECK(Update() == E::Held && Step() && Update() == E::Continue);

    // Streamed candidates may disappear or be rebound while the actor
    // keeps its current clip. Reject before writing any playback request.
    Intent = {{}, {1, 0, 0, 0, 0}, 2};
    const auto Rejected = [&]
    {
        const auto Version = R.GetComponentWriteVersion();
        Match = {Walk, 0.375, 123, false};
        return Update() == E::Invalid && Match.Clip == Walk && Match.Seconds == 0.375
            && Match.Cost == 123 && !Match.bLoop && R.GetComponentWriteVersion() == Version
            && !Read().Request && Read().Clip == Walk && Animation->CopyPose(Actor, {});
    };
    CHECK(Rejected() && Step());
    auto OtherRig = Fast.Desc();
    OtherRig.SkeletonGuid = {9, 3};
    CHECK(Animation->RegisterClip(Run, OtherRig) && Rejected() && Step());
    CHECK(Animation->UnregisterClip(Run));
    const FAnimSpriteKey Sprite[]{{0, 3}};
    auto SpriteTrack = Fast.Desc();
    SpriteTrack.Sprites = Sprite;
    CHECK(Animation->RegisterClip(Run, SpriteTrack) && Rejected() && Step());
    CHECK(Animation->UnregisterClip(Run) && Animation->RegisterClip(Run, Fast.Desc()));

    // A database with another skeleton but identical bone count and clip
    // IDs must fail even when the two registered clips can play together.
    auto WrongSlow = Slow.Desc();
    WrongSlow.SkeletonGuid = OtherRig.SkeletonGuid;
    const FMotionClip Clips[]{{Walk, WrongSlow, 1}, {Run, OtherRig, 2}};
    const auto Wrong = BuildMotionDatabase(Service, {Clips, Bones, Horizons, 0.25, D3});
    CHECK(Wrong && Player.Update(*Wrong, *Animation, R, Actor, Intent, Match) == E::Invalid);
    CHECK(Match.Cost == 123 && Read().Clip == Walk && !Read().Request);
    // At t=.25,.5,.75 the foot is at y=.5,1,.5. Retrying immediately
    // must see the ascent. Retrying a tick later must see the descent.
    Intent.Weights = {0, 1, 0, 0, 0};
    CHECK(Read().TimeSeconds == 0.25 && Update() == E::Held && Step());
    CHECK(Read().TimeSeconds == 0.5 && Animation->UnregisterClip(Run) && Rejected() && Rejected());
    if (Delayed) { CHECK(Step() && Read().TimeSeconds == 0.75); }
    CHECK(Animation->RegisterClip(Run, Fast.Desc()));
    CHECK(Update() == E::Selected && Read().Clip == Run && Read().Request == 1);
    CHECK(Match.Seconds == (Delayed ? 0.75 : 0.0));
    CHECK(Step() && Animation->CopyPose(Actor, {}) && Read().Clip == Run);
    return true;
}

template <ESpaceDimType Dim>
bool Playback(IAnimationService& Service)
{
    TGameplayWorld<Dim> Game;
    auto* Animation = Game.template AddFeature<FAnimationFeature>(FAnimWorldDesc{.MaxInstances = 1});
    CHECK(Animation && Game.Initialize());
    FSource Slow(1), Fast(2);
    const FAnimSpriteKey Walking[]{{0, 10}}, Running[]{{0, 20}};
    FMotionClip Clips[]{{Walk, Slow.Desc(), 1}, {Run, Fast.Desc(), 2}};
    Clips[0].Animation.Sprites = Walking;
    Clips[1].Animation.Sprites = Running;
    CHECK(Animation->RegisterClip(Walk, Clips[0].Animation) && Animation->RegisterClip(Run, Clips[1].Animation));
    const auto DB = BuildMotionDatabase(Service, {Clips, Bones, Horizons, 0.25, Dim});
    CHECK(DB && Service.GetWorldCount() == 1);
    IECSRegistry& R = Game.GetRegistry();
    FAnimationComponent C{Walk, 0, 0.5};
    const auto Actor = R.CreateEntityInPartition(7, C);
    CHECK(Actor.IsValid());
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.25;
    const auto Step = [&] { ++Frame.FrameNumber; return Game.Tick(Frame) == EGameplayTickResult::Success; };
    const auto Read = [&]() -> const auto& { return *R.GetComponentConst<FAnimationComponent>(Actor); };
    FMotionPlayback Player;
    FMotionMatch M{};
    FMotionTrajectoryPoint Goal{{1, 0, 0}};
    FMotionIntent Intent{std::span(&Goal, 1), {1, 0, 0, 1, 0}, 2};
    const auto Update = [&] { return Player.Update(*DB, *Animation, R, Actor, Intent, M); };
    CHECK(Update() == E::Invalid && Step() && Read().TimeSeconds == 0.25);
    CHECK(Update() == E::Selected && M.Clip == Run && M.Seconds == 0.25);
    CHECK(Read().Request == 1 && Read().Clip == Run && Read().StartSeconds == M.Seconds);
    CHECK(Update() == E::Invalid); // The feature hasn't consumed this edit.
    CHECK(Step() && Read().BlendAlpha == 0.5f && Read().TimeSeconds == 0.5 && Read().SpriteFrame == 20);
    auto Proposed = Read();
    const auto BeforeProbe = R.GetComponentWriteVersion();
    CHECK(!Animation->CanSwitchClip(Actor, Proposed)); // no new play request
    ++Proposed.Request;
    CHECK(Animation->CanSwitchClip(Actor, Proposed)); // same-clip restart is a cut
    Proposed.Clip = Walk;
    CHECK(!Animation->CanSwitchClip(Actor, Proposed)); // another positive fade would fail
    Proposed.BlendSeconds = 0;
    CHECK(Animation->CanSwitchClip(Actor, Proposed) && R.GetComponentWriteVersion() == BeforeProbe);
    FAnimBonePose Pose[2];
    CHECK(Animation->CopyPose(Actor, Pose) && Pose[0].Position.X == 0.75f);
    Intent.RequiredTags = 1;
    CHECK(Update() == E::Held && Read().Request == 1 && Read().Clip == Run);
    CHECK(Step() && Read().BlendAlpha == 1 && Animation->CopyPose(Actor, Pose) && Pose[0].Position.X == 1.5f);
    Intent.RequiredTags = 0;
    auto Version = R.GetComponentWriteVersion();
    CHECK(Update() == E::Continue && M.Clip == Run && R.GetComponentWriteVersion() == Version);
    Intent.RequiredTags = 4;
    CHECK(Update() == E::NoMatch && R.GetComponentWriteVersion() == Version && Read().Request == 1);
    Intent.RequiredTags = 0;
    R.GetComponent<FAnimationComponent>(Actor)->bPaused = true;
    CHECK(Step() && Update() == E::Held && Read().Request == 1);
    R.GetComponent<FAnimationComponent>(Actor)->bPaused = false;
    R.SetPartitionGroupActive(7, false);
    CHECK(Step() && Update() == E::Invalid && Animation->GetWorld()->GetInstanceCount() == 0);
    R.SetPartitionGroupActive(7, true);
    CHECK(Step() && Update() == E::Continue);
    // Rounding a still-active fade to half or one would switch the sprite early
    // and allow a second positive fade before Play can accept it.
    R.GetComponent<FAnimationComponent>(Actor)->BlendSeconds = 0.500000001;
    Intent.RequiredTags = 1;
    CHECK(Update() == E::Selected && M.Clip == Walk && Read().Request == 2);
    CHECK(Step() && Read().BlendAlpha < 0.5f && Read().SpriteFrame == 20);
    Intent.RequiredTags = 2;
    CHECK(Update() == E::Held && Step() && Read().BlendAlpha < 1 && Read().SpriteFrame == 10);
    CHECK(Update() == E::Held && Read().Request == 2 && Read().Clip == Walk);
    CHECK(Step() && Read().BlendAlpha == 1 && Update() == E::Selected && Read().Request == 3);
    CHECK(Step() && Read().Clip == Run && Read().BlendAlpha < 0.5f);
    Intent.RequiredTags = 0;
    CHECK(R.DestroyEntity(Actor) && Step() && Update() == E::Invalid);
    const auto Other = R.CreateEntity(C);
    CHECK(Other.Index == Actor.Index && Other.Generation != Actor.Generation && Step());
    Intent.Weights = {0, 1, 0, 0, 0};
    CHECK(Player.Update(*DB, *Animation, R, Other, Intent, M) == E::Held);
    CHECK(Step() && Player.Update(*DB, *Animation, R, Other, Intent, M) == E::Continue);
    CHECK(R.GetComponentConst<FAnimationComponent>(Other)->Request == 0);
    TGameplayWorld<Dim> Second;
    auto* B = Second.template AddFeature<FAnimationFeature>();
    CHECK(B && Second.Initialize() && B->RegisterClip(Walk, Slow.Desc()) && B->RegisterClip(Run, Fast.Desc()));
    IECSRegistry& S = Second.GetRegistry();
    const auto SameSlot = S.CreateEntity(C);
    CHECK(SameSlot.Index == Other.Index && SameSlot.Generation != Other.Generation);
    for (int I = 0; I < 3; ++I) { CHECK(Second.Tick(Frame) == EGameplayTickResult::Success); }
    CHECK(Player.Update(*DB, *B, S, SameSlot, Intent, M) == E::Held);
    S.GetComponent<FAnimationComponent>(SameSlot)->StartSeconds = 0.625;
    CHECK(Second.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(Player.Update(*DB, *B, S, SameSlot, Intent, M) == E::Held);
    CHECK(Player.Update(*DB, *Animation, R, SameSlot, Intent, M) == E::Invalid);
    S.GetComponent<FAnimationComponent>(SameSlot)->Request = UINT32_MAX;
    CHECK(Second.Tick(Frame) == EGameplayTickResult::Success);
    Intent.RequiredTags = 2;
    Intent.Weights = {};
    CHECK(Player.Update(*DB, *B, S, SameSlot, Intent, M) == E::Invalid);
    CHECK(S.GetComponentConst<FAnimationComponent>(SameSlot)->Clip == Walk);
    return true;
}
#endif

class FMotionTests final : public FEngineBase
{
    int OnRun() override
    {
        auto Service = GetAnimationService();
        if (!Service || !Search(*Service, D2) || !Search(*Service, D25) || !Search(*Service, D3)
            || !Turns(*Service) || !InvalidBuild(*Service) || !Exhaustive(*Service) || !Measure(*Service)) { return 1; }
#if defined(MAHO_TEST_MOTION_GAMEPLAY)
        if (!Playback<D2>(*Service) || !Playback<D25>(*Service) || !Playback<D3>(*Service)
            || !Streaming(*Service, false) || !Streaming(*Service, true)) { return 1; }
#endif
        if (!Midpoints(*Service)) { return 1; }
        return Service->GetWorldCount() ? 1 : 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FMotionTests)
