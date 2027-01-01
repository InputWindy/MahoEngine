// Copyright (c) 2026 Maho Engine contributors.
#include <Animation/IAnimation.h>
#if defined(MAHO_ANIMATION_GAMEPLAY)
#include <AnimationFeature/AnimationFeature.h>
#include <GameplayFramework/GameplayFramework.h>
#endif
#include <MahoPlugins.h>
#include <Runtime/Async/AsyncHost.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <string>
#include <vector>

namespace
{
using namespace Maho;
#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "Animation line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

constexpr auto D2 = ESpaceDimType::Space2D;
constexpr auto D25 = ESpaceDimType::Space2_5D;
constexpr auto D3 = ESpaceDimType::Space3D;
constexpr float NaN = std::numeric_limits<float>::quiet_NaN();
constexpr FAnimSpriteKey Frames[] = {{0, 11}, {0.25f, 22}, {0.75f, 33}};

bool Near(double A, double B) { return std::abs(A - B) < 1e-5; }

void Tick(IAnimationWorld& World, double Delta)
{
    FSimulationClock Clock{};
    Clock.DeltaTime = Delta;
    World.Evaluate(Clock);
}

bool TestSpritePlayback(IAnimationService& Service)
{
    CHECK(!Service.CreateWorld({D2, 0, "empty"}));
    CHECK(!Service.CreateWorld({static_cast<ESpaceDimType>(99), 1, "invalid"}));
    std::string Name = "Sprite";
    auto* A = Service.CreateWorld({D2, 1, Name});
    auto* B = Service.CreateWorld({D25, 1, "Map"});
    Name.clear();
    CHECK(A && B && A->GetName() == "Sprite" && B->GetDimension() == D25);
    CHECK(Service.GetWorldCount() == 2 && !Service.DestroyWorld(nullptr));

    const auto Clip = A->RegisterClip({1, {}, {}, Frames});
    const auto Other = B->RegisterClip({1, {}, {}, Frames});
    CHECK(Clip.IsValid() && Other.IsValid() && !B->CreateInstance(Clip).IsValid());
    const auto Left = A->CreateInstance(Clip);
    const auto Right = B->CreateInstance(Other);
    CHECK(Left.IsValid() && Right.IsValid() && !B->DestroyInstance(Left));
    // These handles alias the low 32 bits of a live generation. A truncated
    // comparison would let an earlier lifetime seek or destroy the new player.
    auto Alias = Left;
    Alias.Generation ^= UINT64_C(1) << 32;
    CHECK(Alias != Left && !A->Seek(Alias, 0.5) && !A->DestroyInstance(Alias));
    Alias.Generation = Left.Generation == UINT64_MAX ? UINT64_MAX - 1 : UINT64_MAX;
    CHECK(!A->SetPaused(Alias, true));
    CHECK(!A->CreateInstance(Clip).IsValid() && !A->UnregisterClip(Clip));
    FAnimPlaybackState State{};
    CHECK(A->GetPlayback(Left, State) && State.bHasSprite && State.SpriteFrame == 11);
    Tick(*A, 0.25);
    CHECK(A->GetPlayback(Left, State) && State.SpriteFrame == 22);
    CHECK(A->SetPaused(Left, true));
    Tick(*A, 1.5);
    CHECK(A->GetPlayback(Left, State) && State.bPaused && State.TimeSeconds == 0.25);
    CHECK(A->Seek(Left, -0.25) && A->GetPlayback(Left, State) && State.SpriteFrame == 33);
    CHECK(A->SetPaused(Left, false) && A->SetPlayRate(Left, -2));
    Tick(*A, 12.5);
    CHECK(A->GetPlayback(Left, State) && State.TimeSeconds == 0.75);
    Tick(*A, 0.25);
    CHECK(A->GetPlayback(Left, State) && State.TimeSeconds == 0.25);
    CHECK(A->Play(Left, Clip, {1, -1, false}));
    Tick(*A, 2);
    CHECK(A->GetPlayback(Left, State) && State.bFinished && State.TimeSeconds == 0);
    CHECK(A->SetPlayRate(Left, 1));
    Tick(*A, 1.5);
    CHECK(A->GetPlayback(Left, State) && State.bFinished && State.SpriteFrame == 33);
    CHECK(!A->Seek(Left, NaN) && !A->SetPlayRate(Left, NaN));
    CHECK(!A->CanPlay(Left, Other) && !A->CanPlay(Left, Clip, {}, -1));
    CHECK(!A->CanPlay(Left, Clip, {NaN}) && !A->CanPlay(Left, Clip, {0, NaN}));
    CHECK(!A->Play(Left, Other) && !A->Play(Left, Clip, {}, -1));
    Tick(*A, NaN);
    CHECK(A->GetPlayback(Left, State) && State.TimeSeconds == 1);
    constexpr FAnimSpriteKey OtherFrames[] = {{0, 44}};
    const auto Cut = A->RegisterClip({1, {}, {}, OtherFrames});
    CHECK(A->Play(Left, Cut, {}, 1));
    Tick(*A, 0.25);
    CHECK(A->GetPlayback(Left, State) && State.SpriteFrame == 33);
    Tick(*A, 0.25);
    CHECK(A->GetPlayback(Left, State) && State.SpriteFrame == 44);
    CHECK(A->Seek(Left, 0) && A->GetPlayback(Left, State) && State.BlendAlpha == 1);
    CHECK(A->DestroyInstance(Left) && !A->DestroyInstance(Left));
    const auto Fresh = A->CreateInstance(Clip);
    CHECK(Fresh.Index == Left.Index && Fresh.Generation != Left.Generation);
    CHECK(!A->GetPlayback(Left, State) && !A->Seek(Left, 1));
    CHECK(A->DestroyInstance(Fresh) && A->UnregisterClip(Clip));
    CHECK(!A->CreateInstance(Clip).IsValid() && Service.DestroyWorld(A));
    auto* Replacement = Service.CreateWorld({D2, 1, "Replacement"});
    CHECK(Replacement);
    const auto NewClip = Replacement->RegisterClip({1, {}, {}, Frames});
    CHECK(NewClip.IsValid() && NewClip != Clip && !Replacement->CreateInstance(Clip).IsValid());
    auto Old = Fresh;
    for (int I = 0; I < 16384; ++I)
    {
        const auto Current = Replacement->CreateInstance(NewClip);
        CHECK(Current.IsValid() && Current != Old);
        CHECK(!Replacement->GetPlayback(Left, State) && !Replacement->DestroyInstance(Old));
        CHECK(Replacement->DestroyInstance(Current));
        Old = Current;
    }
    CHECK(Service.DestroyWorld(Replacement));
    CHECK(B->GetPlayback(Right, State) && State.TimeSeconds == 0);
    CHECK(Service.DestroyWorld(B) && !Service.GetWorldCount());
    return true;
}

bool TestMembership(IAnimationService& Service)
{
    auto* World = Service.CreateWorld({D2, 6, "Motion"});
    CHECK(World);
    const auto A = World->RegisterClip({1, {}, {}, Frames});
    const auto B = World->RegisterClip({1, {}, {}, Frames});
    const auto Sleeping = World->CreateInstance(A, {0, 0});
    const auto Backward = World->CreateInstance(A, {0.25, -1, false});
    const auto Loop = World->CreateInstance(A);
    const auto Paused = World->CreateInstance(A);
    const auto Fading = World->CreateInstance(A, {0, 0});
    const auto OneShot = World->CreateInstance(A, {0.75, 1, false});
    std::array<std::uint32_t, 6> Indices{Sleeping.Index, Backward.Index, Loop.Index,
        Paused.Index, Fading.Index, OneShot.Index};
    std::sort(Indices.begin(), Indices.end());
    CHECK(std::adjacent_find(Indices.begin(), Indices.end()) == Indices.end());
    CHECK(World->SetPaused(Paused, true) && World->Play(Fading, B, {0, 0}, 0.5));
    FSimulationClock Clock{};
    CHECK(World->Evaluate(Clock).empty());
    Clock.DeltaTime = 0.25;
    auto Matches = [&](std::initializer_list<FAnimInstanceHandle> Expected)
    {
        const auto Advanced = World->Evaluate(Clock);
        return std::ranges::is_permutation(Advanced, Expected);
    };
    CHECK(Matches({Backward, Loop, Fading, OneShot}));
    CHECK(Matches({Loop, Fading}));
    CHECK(Matches({Loop}));
    CHECK(World->Seek(Backward, 0.25) && World->SetPlayRate(OneShot, -1));
    CHECK(World->SetPaused(Paused, false) && World->SetPlayRate(Sleeping, 1));
    CHECK(Matches({Backward, Loop, Paused, Sleeping, OneShot}));
    CHECK(World->DestroyInstance(Loop) && World->DestroyInstance(Fading));
    const auto New = World->CreateInstance(A);
    CHECK(New.Index == Fading.Index && New != Fading && !World->SetPaused(Fading, false));
    CHECK(Matches({Paused, Sleeping, OneShot, New}));
    CHECK(World->SetPlayRate(Sleeping, 0) && World->SetPaused(New, true));
    CHECK(Matches({Paused, OneShot}));
    CHECK(Matches({Paused, OneShot}));
    CHECK(Matches({Paused}));
    CHECK(World->DestroyInstance(Paused) && Matches({}) && World->GetInstanceCount() == 4);
    return Service.DestroyWorld(World);
}

struct FRig
{
    std::array<FSkeletonBoneDesc, 2> Bones{};
    FAnimationChannelData Channel;

    FRig()
    {
        Bones[0].Name = "root";
        Bones[1].Name = "joint";
        Bones[1].ParentIndex = 0;
        Bones[1].LocalRestPos[0] = 1;
        Channel.BoneName = "root"; // Name fallback, no explicit bone index.
        Channel.PositionKeys = {{0, {0, 0, 0}}, {1, {4, 0, 0}}, {2, {10, 0, 0}}};
        Channel.RotationKeys = {{0, {0, 0, 0, 1}}, {2, {0, 0, 1, 0}}};
        Channel.ScaleKeys = {{0, {1, 1, 1}}, {2, {3, 3, 1}}};
    }

    FAnimClipDesc Desc() const { return {2, Bones, { &Channel, 1 }, {}}; }
};

bool TestRigAndBlend(IAnimationService& Service)
{
    auto* World = Service.CreateWorld({D3, 16, "Skeletal"});
    CHECK(World);
    FRig Rig;
    // Use actual cooked value types across serialization and a short-lived input buffer.
    std::vector<std::byte> Bytes;
    SerializeAnimationTracks({{Rig.Channel}}, Bytes);
    FAnimationClipTrackPayload Tracks;
    CHECK(DeserializeAnimationTracks(Bytes, Tracks));
    const auto A = World->RegisterClip({2, Rig.Bones, Tracks.Channels, {}});
    Tracks.Channels.clear();
    const auto Player = World->CreateInstance(A, {0, 1, false});
    CHECK(Player.IsValid());
    std::array<FAnimBonePose, 2> Local{};
    std::array<FMat4, 2> Model{};
    Local[0].Position.X = -10;
    CHECK(!World->CopyPose(Player, {Local.data(), 1}, Model) && Local[0].Position.X == -10);
    Tick(*World, 1);
    CHECK(World->CopyPose(Player, Local, Model));
    CHECK(Near(Local[0].Position.X, 4) && Near(Local[0].Scale.X, 2));
    CHECK(Near(Local[1].Position.X, 1));
    const auto Joint = Model[1].TransformPoint({});
    CHECK(Near(Joint.X, 4) && Near(Joint.Y, 2)); // parent rotation 90°, scale 2
    Rig.Channel.PositionKeys = {{0, {20, 0, 0}}, {2, {24, 0, 0}}};
    Rig.Channel.RotationKeys = {{0, {0, 0, 0, -1}}, {2, {0, 0, 0, 1}}};
    Rig.Channel.ScaleKeys.clear();
    const auto B = World->RegisterClip(Rig.Desc());
    CHECK(B.IsValid() && World->CanPlay(Player, B, {}, 1));
    FAnimPlaybackState Unchanged{};
    CHECK(World->GetPlayback(Player, Unchanged) && Unchanged.Clip == A && Unchanged.TimeSeconds == 1);
    CHECK(World->Play(Player, B, {}, 1));
    CHECK(!World->UnregisterClip(A) && !World->UnregisterClip(B));
    CHECK(!World->CanPlay(Player, A, {}, 0.5) && World->CanPlay(Player, A));
    CHECK(!World->Play(Player, A, {}, 0.5));
    Tick(*World, 0.5);
    FAnimPlaybackState State{};
    CHECK(World->GetPlayback(Player, State) && Near(State.BlendAlpha, 0.5));
    CHECK(World->CopyPose(Player, Local));
    CHECK(Near(Local[0].Position.X, 14)); // 0.5 * (source at 1.5s = 7, target at 0.5s = 21)
    CHECK(Near(Local[0].Scale.X, 1.75));
    CHECK(World->SetPaused(Player, true));
    Tick(*World, 1);
    CHECK(World->GetPlayback(Player, State) && Near(State.BlendAlpha, 0.5));
    CHECK(World->SetPaused(Player, false));
    Tick(*World, 0.5);
    CHECK(World->CopyPose(Player, Local) && Near(std::abs(Local[0].Rotation.W), 1));
    CHECK(Near(Local[0].Position.X, 22) && World->CanPlay(Player, A) && World->UnregisterClip(A));
    CHECK(!World->CanPlay(Player, A));
    Rig.Bones[1].Name = "other";
    const auto WrongRig = World->RegisterClip(Rig.Desc());
    CHECK(WrongRig.IsValid() && !World->CanPlay(Player, WrongRig) && !World->Play(Player, WrongRig));
    CHECK(World->GetPlayback(Player, State) && State.Clip == B);
    CHECK(World->DestroyInstance(Player) && World->UnregisterClip(B));
    return Service.DestroyWorld(World);
}

bool TestValidationAndPlanes(IAnimationService& Service)
{
    auto* Flat = Service.CreateWorld({D2, 4, "XY"});
    auto* Map = Service.CreateWorld({D25, 4, "XY+Z"});
    auto* Full = Service.CreateWorld({D3, 4, "XYZ"});
    CHECK(Flat && Map && Full);
    FRig Rig;
    auto Desc = Rig.Desc();
    Desc.Interpolation = EAnimInterpolation::Step;
    const auto FlatPlayer = Flat->CreateInstance(Flat->RegisterClip(Desc));
    CHECK(FlatPlayer.IsValid());
    Tick(*Flat, 1.75);
    std::array<FAnimBonePose, 2> Local;
    CHECK(Flat->CopyPose(FlatPlayer, Local) && Local[0].Position.X == 4);
    Rig.Bones[1].LocalRestPos[2] = 8;
    CHECK(!Flat->RegisterClip(Desc).IsValid());
    const auto MapPlayer = Map->CreateInstance(Map->RegisterClip(Desc));
    CHECK(Map->CopyPose(MapPlayer, Local) && Local[1].Position.Z == 8);
    Rig.Channel.RotationKeys[1] = {2, {1, 0, 0, 0}};
    CHECK(!Map->RegisterClip(Desc).IsValid());
    CHECK(Full->RegisterClip(Desc).IsValid());
    Rig.Channel.RotationKeys[1] = {2, {0, 0, 0, 0}};
    CHECK(!Full->RegisterClip(Desc).IsValid());
    Rig.Channel.RotationKeys.clear();
    Rig.Channel.PositionKeys[1].Time = 0;
    CHECK(!Full->RegisterClip(Desc).IsValid());
    Rig.Channel.PositionKeys[1].Time = NaN;
    CHECK(!Full->RegisterClip(Desc).IsValid());
    Rig.Channel.PositionKeys.clear();
    Rig.Bones[0].ParentIndex = 1;
    CHECK(!Full->RegisterClip(Desc).IsValid());
    Rig.Bones[0].ParentIndex = -1;
    Rig.Channel.BoneIndex = 3;
    CHECK(!Full->RegisterClip(Desc).IsValid());
    Rig.Channel.BoneIndex = 0;
    Rig.Bones[0].LocalRestScale[2] = NaN;
    CHECK(!Full->RegisterClip(Desc).IsValid());
    CHECK(!Full->RegisterClip({NaN, {}, {}, Frames}).IsValid());
    CHECK(!Full->RegisterClip({0, {}, {}, Frames}).IsValid());
    CHECK(Service.DestroyWorld(Full) && Service.DestroyWorld(Flat) && Service.DestroyWorld(Map));
    return true;
}

bool TestParallelWorlds(FServiceRegistry& Registry)
{
    auto Host = CreateAsyncHost(4, Plugins);
    CHECK(Host);
    auto& Tasks = Host->Project().TaskSystem();
    Tasks.Advance(1);
    std::atomic<bool> Passed{true};
    const auto Batch = Tasks.ParallelFor("AnimationWorlds", 256, 8, [&](FTaskBuilder&)
    {
        return [&](std::size_t Begin, std::size_t End)
        {
            auto Service = GetAnimationService(Registry);
            if (!Service) { Passed = false; return; }
            for (auto I = Begin; I < End; ++I)
            {
                auto* World = Service->CreateWorld({D2, 1, "Concurrent"});
                if (!World) { Passed = false; return; }
                const auto Clip = World->RegisterClip({1, {}, {}, Frames});
                const auto Player = World->CreateInstance(Clip);
                Tick(*World, 0.75);
                FAnimPlaybackState State{};
                if (!World->GetPlayback(Player, State) || State.SpriteFrame != 33
                    || !Service->DestroyWorld(World)) { Passed = false; return; }
            }
        };
    });
    CHECK(Batch.IsValid());
    Tasks.Wait(Batch);
    Host->DrainProject();
    return Passed.load();
}

bool Benchmark(IAnimationService& Service)
{
    constexpr int Count = 1024;
    constexpr int BoneCount = 32;
    constexpr int Iterations = 24;
    auto* World = Service.CreateWorld({D3, Count, "Crowd"});
    CHECK(World && Service.GetWorldCount() == 1);
    std::vector<FSkeletonBoneDesc> Bones(BoneCount);
    std::vector<FAnimationChannelData> Tracks(BoneCount);
    for (int I = 0; I < BoneCount; ++I)
    {
        Bones[I].ParentIndex = I - 1;
        Tracks[I].BoneIndex = I;
        for (int K = 0; K <= 32; ++K)
        {
            Tracks[I].PositionKeys.push_back({K / 32.0f, {static_cast<float>(K), 0, 0}});
        }
    }
    const auto Clip = World->RegisterClip({1, Bones, Tracks, {}});
    std::array<FAnimInstanceHandle, Count> Handles;
    for (auto& Handle : Handles)
    {
        Handle = World->CreateInstance(Clip);
        CHECK(Handle.IsValid());
    }
    CHECK(!World->CreateInstance(Clip).IsValid());
    const auto Start = std::chrono::steady_clock::now();
    for (int Frame = 0; Frame < Iterations; ++Frame) { Tick(*World, 1.0 / 32); }
    const auto Elapsed = std::chrono::steady_clock::now() - Start;
    std::array<FMat4, BoneCount> Matrices;
    CHECK(World->CopyPose(Handles.back(), {}, Matrices));
    CHECK(Near(Matrices.back().TransformPoint({}).X, Iterations * BoneCount));
    std::printf("Animation 1024 x 32 position tracks: %.4f ms/frame\n",
        std::chrono::duration<double, std::milli>(Elapsed).count() / Iterations);

    for (int Pass = 0; Pass < 32; ++Pass)
    {
        for (auto& Handle : Handles)
        {
            const auto Old = Handle;
            CHECK(World->DestroyInstance(Old));
            Handle = World->CreateInstance(Clip);
            CHECK(Handle.IsValid() && !World->DestroyInstance(Old));
        }
    }
    CHECK(World->GetInstanceCount() == Count);
    return Service.DestroyWorld(World);
}

#if defined(MAHO_ANIMATION_GAMEPLAY)
bool TestFramework(FServiceRegistry& Registry, IAnimationService& Service)
{
    TGameplayWorld<D2> Game;
    auto* Feature = Game.AddFeature<FAnimationFeature>();
    CHECK(Feature && Game.Initialize({"Animated"}, Registry));
    auto* World = Feature->GetWorld();
    CHECK(World && World->GetDimension() == D2 && World->GetName() == "Animated.Animation");
    const auto H = World->CreateInstance(World->RegisterClip({1, {}, {}, Frames}));
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.25;
    CHECK(Game.Tick(Frame) == EGameplayTickResult::Success);
    FAnimPlaybackState State{};
    CHECK(World->GetPlayback(H, State) && State.SpriteFrame == 22);
    Game.Shutdown();
    CHECK(!Service.GetWorldCount());
    return true;
}
#endif

struct FReservedService final : IAnimationService
{
    IAnimationWorld* CreateWorld(const FAnimWorldDesc&) noexcept override { return nullptr; }
    bool DestroyWorld(IAnimationWorld*) noexcept override { return false; }
    std::size_t GetWorldCount() const noexcept override { return 0; }
};

bool Run(FModuleManager& Manager, FServiceRegistry& Registry)
{
    auto Service = GetAnimationService(Registry);
    CHECK(Service && TestSpritePlayback(*Service) && TestMembership(*Service) && TestRigAndBlend(*Service));
    CHECK(TestValidationAndPlanes(*Service) && TestParallelWorlds(Registry));
    CHECK(Benchmark(*Service));
#if defined(MAHO_ANIMATION_GAMEPLAY)
    CHECK(TestFramework(Registry, *Service));
#endif
    auto* World = Service->CreateWorld({D2, 2, "Stop"});
    CHECK(World);
    const auto Clip = World->RegisterClip({1, {}, {}, Frames});
    const auto H = World->CreateInstance(Clip);
    CHECK(Manager.BeginUninstallAll().IsPending());
    CHECK(!GetAnimationService(Registry) && !Service->CreateWorld({}));
    CHECK(!World->CreateInstance(Clip).IsValid() && !World->Seek(H, 0.2));
    Tick(*World, 0.75);
    FAnimPlaybackState State{};
    CHECK(World->GetPlayback(H, State) && State.TimeSeconds == 0);
    CHECK(World->DestroyInstance(H) && World->UnregisterClip(Clip));
    CHECK(Service->DestroyWorld(World) && Manager.Poll().IsPending());
    Service.Reset();
    CHECK(Manager.Wait());
    return true;
}
} // namespace

int main()
{
    using namespace Maho;
    FReservedService Reserved;
    FServiceRegistry Registry;
    FModuleManager Manager(Registry);
    const auto Directory = std::filesystem::current_path();
    if (!Registry.Register<IAnimationService>(&Reserved)) { return 1; }
    const auto Conflict = Manager.InstallBatch(Plugins, Directory);
    if (Conflict.Status != EModuleOperationStatus::Failed || Manager.InstalledCount() != 0
        || !Registry.Unregister<IAnimationService>(&Reserved)) { return 1; }
    if (!Manager.InstallBatch(Plugins, Directory)) { return 1; }
    const bool Passed = Run(Manager, Registry);
    if (Manager.GetOperationStatus() == EModuleOperationStatus::Pending && !Manager.Wait()) { return 1; }
    if (!Manager.UninstallAll()) { return 1; }
    return Passed && Registry.Count() == 0 ? 0 : 1;
}
