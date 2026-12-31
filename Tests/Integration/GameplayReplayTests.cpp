// Copyright (c) 2026 Maho Engine contributors.
#include <AIFeature/AIFeature.h>
#include <AnimationFeature/AnimationFeature.h>
#include <Archive/IArchive.h>
#include <EntryPoint.h>
#include <GameplayFramework/GameplayReplay.h>
#include <GameplayFramework/GameplayReplayArchive.h>
#include <NavigationFeature/NavigationFeature.h>
#include <PhysicsFeature/PhysicsFeature.h>
#include <Reflect/IReflect.h>
#include <Runtime/EngineBase.h>
#include <SceneFeature/SceneFeature.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <vector>

namespace
{
using namespace Maho;
using EError = EGameplayReplayError;
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "Gameplay.Replay line %d: %s\n", \
    __LINE__, #__VA_ARGS__); return false; } } while (false)

constexpr auto D3 = ESpaceDimType::Space3D;
constexpr FAssetGuid Walk{2, 1}, Patrol{3, 1};
constexpr std::uint64_t SceneVersion = 1234;
constexpr std::uint64_t Seed = 7919;

struct FTraits : TGameplayTraits<D3>
{
    static constexpr double DefaultFixedDt = 0.125;
};

// Commands address the authored object. Neither commands nor observations retain runtime handles.
struct FCommand
{
    std::uint64_t Target = 0;
    float Speed = 0; // Positive speeds replace the current velocity. Zero preserves it.
    std::uint64_t Facts = 0;
    bool Respawn = false;
    bool PauseClip = false;
};

struct FObservation
{
    std::uint64_t Tick = 0;
    std::uint64_t FixedSteps = 0;
    double Pending = 0;
    double Origin = 0;
    double X = 0;
    float Speed = 0;
    double PathCost = 0;
    std::uint32_t Action = 0;
    std::uint64_t Revision = 0;
    double ClipTime = 0;
    std::uint32_t Sprite = 0;
    std::uint64_t ActorId = 0;
    bool operator==(const FObservation&) const = default;
};
using FTape = TGameplayReplay<std::uint64_t, FCommand, FObservation>;

struct FWorld
{
    FEntityGuid Actor{};
    TSceneFeature<D3> Scene{FSceneFeatureDesc{.OriginPolicy = ELwcPolicyType::TileRebase}};
    FPhysicsFeature Physics;
    FNavigationFeature Nav;
    FAIFeature AI;
    FAnimationFeature Animation;
    TGameplayFramework<TGameplayPolicyAdapter<D3, FTraits>> Game;

    explicit FWorld(double ThinkBudget = 0)
        : AI(FAIWorldDesc{.ThinkBudgetMs = ThinkBudget, .MaxDecisionsPerTick = 1}) {}

    FEntity Resolve() const { return Scene.FindEntityByGuid(Actor); }

    bool Spawn()
    {
        FLocalTransform3DComponent Local{};
        Local.Value.Position = {4, 0, 2};
        const auto E = Scene.SpawnNode(Actor, Local.Value, {0.5f, 0.5f, 0.5f}, 7);
        auto& R = Game.GetRegistry();
        FRigidBodyComponent Rigid{};
        Rigid.Config.GravityScale = 0;
        return E.IsValid() && R.AddComponent(E, Rigid) && R.AddComponent(E, FColliderComponent{})
            && R.AddComponent(E, FRigidBodyInputComponent{}) && R.AddComponent(E, FNavAgentComponent{})
            && R.AddComponent(E, FAIAgentComponent{Patrol}) && R.AddComponent(E, FAnimationComponent{Walk});
    }

    bool Initialize(const std::uint64_t& Value)
    {
        Actor = {17, Value};
        if (!Game.AttachExternalFeature(&Scene) || !Game.AttachExternalFeature(&Physics)
            || !Game.AttachExternalFeature(&Nav) || !Game.AttachExternalFeature(&AI)
            || !Game.AttachExternalFeature(&Animation) || !Game.Initialize({"Replay"})) { return false; }
        const FNavAreaTriangle Floor[] = {{{0, 0, 0}, {256, 0, 0}, {0, 0, 256}}};
        const FAITransition Wake[]{{1, 1, 0, 0.25}}, Sleep[]{{0, 0, 1}};
        const FAIStateDesc Rules[]{{10, Wake}, {20, Sleep}};
        const FAnimSpriteKey Keys[]{{0, 101}, {0.25f, 102}, {0.75f, 103}};
        return Nav.GetWorld()->ReplaceSurface(Floor) == ENavResult::Success
            && AI.RegisterProgram(Patrol, Rules) && Animation.RegisterClip(Walk, {1, {}, {}, Keys})
            && Spawn();
    }

    bool Apply(const FCommand& Cmd)
    {
        const auto Old = Scene.FindEntityByGuid({17, Cmd.Target});
        if (!Old.IsValid()) { return false; }
        if (Cmd.Respawn && (!Scene.DestroyNode(Old) || !Spawn() || Resolve() == Old)) { return false; }
        auto& R = Game.GetRegistry();
        const auto E = Resolve();
        if (Cmd.Speed > 0) { R.GetComponent<FRigidBodyInputComponent>(E)->LinearVelocity = FVec3{Cmd.Speed, 0, 0}; }
        R.GetComponent<FNavAgentComponent>(E)->Goal = {Cmd.Facts ? 96.0 : 80.0, 0, 2};
        R.GetComponent<FAIAgentComponent>(E)->Facts = Cmd.Facts;
        R.GetComponent<FAnimationComponent>(E)->bPaused = Cmd.PauseClip;
        return true;
    }

    FObservation Observe() const
    {
        const auto E = Resolve();
        const auto& R = Game.GetRegistry();
        const auto* Transform = R.GetComponentConst<FWorldTransform3DComponent>(E);
        if (!Transform) { return {}; }
        if (!Game.GetTickProgress().CompletedTick)
        {
            return {.X = Transform->Absolute.Position.X, .ActorId = Actor.Low};
        }
        const auto* Clip = R.GetComponentConst<FAnimationComponent>(E);
        const auto* Path = Nav.GetPath(E);
        FPhysicsBodyState Body{};
        FAIDecision Decision{};
        if (!Clip || !Clip->bHasSprite || !Path || !Path->bComplete || Path->Waypoints.empty()
            || Path->Waypoints.front() != Transform->Absolute.Position
            || !Physics.GetWorld()->GetBodyState(Physics.GetBody(E), Body)
            || Body.Position != Transform->RelativePosition
            || !AI.GetDecision(E, Decision) || !Decision.HasConsumedFacts()) { return {}; }
        const auto& Time = Game.GetClock();
        return {Game.GetTickProgress().CompletedTick, Time.CompletedFixedSteps, Time.PendingFixedTime,
            Game.GetOrigin().X, Transform->Absolute.Position.X, Body.LinearVelocity.X, Path->Cost,
            Decision.Action, Decision.Revision, Clip->TimeSeconds, Clip->SpriteFrame, Actor.Low};
    }
};

bool Run(IArchiveService& Archive)
{
    struct FRealtimeWorld : FWorld { FRealtimeWorld() : FWorld(1) {} };
    std::unique_ptr<FRealtimeWorld> Realtime;
    FTape Tape;
    const auto Timed = Tape.Start(Realtime, Seed, SceneVersion);
    CHECK(Timed.Error == EError::UnsupportedFeature && Timed.Feature == "AI" && !Realtime);
    std::unique_ptr<FWorld> Live;
    CHECK(Tape.Start(Live, Seed, SceneVersion) && Live);
    CHECK(Tape.Initial.ActorId == Seed && Tape.Initial.X == 4);
    CHECK(Tape.Record(*Live, {}, {Seed, 2, 1}, 0).Error == EError::Capacity);
    CHECK(Tape.Record(*Live, {.bWaitTasksAtFrameEnd = false}, {Seed, 2, 1}).Error == EError::Input);
    CHECK(Tape.Steps.empty() && Live->Observe() == Tape.Initial);
    const auto InitialEntity = Live->Resolve();
    auto Record = [&](double Dt, double Focus, FCommand Input)
    {
        const FGameplayFrameParams Params{1 + Tape.Steps.size() / 2, Dt, {Focus, 0, 0}};
        return Tape.Record(*Live, Params, Input) && Tape.Steps.back().Expected.Tick == Tape.Steps.size();
    };
    CHECK(Record(0, 0, {Seed, 2, 1}));
    CHECK(Record(0.0625, 0, {Seed, 0, 1}));
    CHECK(Record(0.25, 8192, {Seed, 0, 1}));
    const auto Sample = Live->Observe();
    CHECK(Sample.Origin == 8192 && Sample.FixedSteps == 2 && Sample.X == 4.5 && Sample.Speed == 2);
    CHECK(Sample.Action == 20 && Sample.Sprite == 102 && Sample.ClipTime == 0.3125);
    for (std::size_t I = 0; I < 64; ++I)
    {
        const bool Respawn = I == 31;
        CHECK(Record(0.125, (I / 8) % 2 ? 8192 : 0,
            {Seed, Respawn ? 4.0f : 0.0f, (I / 4) % 2, Respawn, I % 5 == 0}));
    }
    CHECK(InitialEntity != Live->Resolve() && !Live->Game.GetRegistry().IsAlive(InitialEntity));
    // Save after exhausting the fixed-step budget. A zero-delta tick must repay the same debt.
    CHECK(Record(1.3125, 8192, {Seed, 0, 1}));
    const auto Before = Live->Observe();
    CHECK(Before.Pending == 0.375 && Before.Speed == 4);

    constexpr auto Binary = EArchiveFormatType::Binary;
    std::vector<std::byte> Bytes;
    CHECK(Archive.Serialize(Tape, Binary, Bytes).bSucceeded && !Bytes.empty());
    FTape Saved{};
    std::unique_ptr<FWorld> Restored;
    CHECK(Saved.Start(Restored, Seed, SceneVersion));
    const auto* OriginalWorld = Restored.get();
    CHECK(LoadGameplayReplay(Archive, std::span(Bytes).first(Bytes.size() - 1), Saved, Restored,
        SceneVersion, 100).Error == EError::InvalidRecording);
    auto Future = Bytes;
    // MARC prefix contains magic, format, type-name length and the registered type name.
    Future.at(12 + std::string_view("Gameplay.Replay").size()) = std::byte{2};
    CHECK(LoadGameplayReplay(Archive, Future, Saved, Restored, SceneVersion, 100).Error == EError::InvalidRecording);
    CHECK(LoadGameplayReplay(Archive, Bytes, Saved, Restored, SceneVersion, 67).Error == EError::Capacity);
    CHECK(LoadGameplayReplay(Archive, Bytes, Saved, Restored, SceneVersion + 1, 68).Error == EError::WrongScenario);
    CHECK(Restored.get() == OriginalWorld && !Saved.Count && Restored->Observe() == Saved.Initial);
    CHECK(LoadGameplayReplay(Archive, Bytes, Saved, Restored, SceneVersion, 68));
    CHECK(Saved.Steps.size() == Tape.Steps.size() && Restored->Observe() == Before);
    using FClock = std::chrono::steady_clock;
    const auto Begin = FClock::now();
    constexpr int Rounds = 8;
    for (int I = 0; I < Rounds; ++I)
    {
        const auto Result = Saved.Restore(Restored, SceneVersion);
        CHECK(Result && Result.Tick == Tape.Steps.size() && Restored && Restored->Observe() == Before);
        CHECK(Restored->Actor == Live->Actor && Restored->Resolve() != Live->Resolve());
        CHECK(!Restored->Game.GetRegistry().IsAlive(Live->Resolve()));
    }
    const auto Micros = std::chrono::duration<double, std::micro>(FClock::now() - Begin).count();
    std::printf("gameplay_replay ticks=%zu bytes=%zu rounds=%d restore_us=%.1f\n",
        Saved.Steps.size(), Bytes.size(), Rounds, Micros / Rounds);

    const auto* Preserved = Restored.get();
    CHECK(Saved.Restore(Restored, SceneVersion + 1).Error == EError::WrongScenario);
    CHECK(Restored.get() == Preserved && Restored->Observe() == Before);
    auto Bad = Saved;
    ++Bad.Seed;
    const auto Initial = Bad.Restore(Restored, SceneVersion);
    CHECK(Initial.Error == EError::Diverged && Initial.Tick == 0 && Restored.get() == Preserved);
    Bad = Saved;
    Bad.Steps.back().Debt = 0;
    const auto Clock = Bad.Restore(Restored, SceneVersion);
    CHECK(Clock.Error == EError::Diverged && Clock.Tick == Saved.Count && Restored.get() == Preserved);
    Bad = Saved;
    Bad.Steps[7].ElapsedTime += 1;
    CHECK(Bad.Restore(Restored, SceneVersion).Error == EError::Diverged && Restored.get() == Preserved);
    Bad = Saved;
    Bad.Steps[32].Expected.Sprite += 1;
    const auto Mismatch = Bad.Restore(Restored, SceneVersion);
    CHECK(Mismatch.Error == EError::Diverged && Mismatch.Tick == 33 && Restored.get() == Preserved
        && Restored->Observe() == Before);
    Bad = Saved;
    Bad.Steps[1].Input.Target += 1;
    const auto Unknown = Bad.Restore(Restored, SceneVersion);
    CHECK(Unknown.Error == EError::Input && Unknown.Tick == 2 && Restored.get() == Preserved
        && Restored->Observe() == Before);

    auto Continued = Saved;
    for (std::size_t I = 0; I < 32; ++I)
    {
        const FGameplayFrameParams Frame{I, I ? 0.0625 : 0, {I < 8 ? 8192.0 : 0.0, 0, 0}};
        const FCommand Cmd{Seed, I == 15 ? 2.0f : 0.0f, (I / 3) % 2, I == 15, I % 7 == 1};
        CHECK(Tape.Record(*Live, Frame, Cmd) && Continued.Record(*Restored, Frame, Cmd));
        const auto& Original = Tape.Steps.back().Expected;
        CHECK(Original.Tick == Tape.Steps.size() && Original == Continued.Steps.back().Expected);
        if (I == 0)
        {
            CHECK(Original.Pending == 0 && Original.FixedSteps == Before.FixedSteps + 3);
            CHECK(Original.X == Before.X + 1.5 && Original.ClipTime == Before.ClipTime);
        }
    }
    CHECK(Continued.Restore(Restored, SceneVersion) && Restored->Observe() == Live->Observe());
    return true;
}

bool Test()
{
    auto Reflect = GetReflectRegistry();
    auto Archive = GetArchiveService();
    CHECK(Reflect && Archive);
    CHECK(TReflectTypeBuilder<FCommand>("ReplayCommand")
        .Field("Target", &FCommand::Target).Field("Speed", &FCommand::Speed)
        .Field("Facts", &FCommand::Facts).Field("Respawn", &FCommand::Respawn)
        .Field("PauseClip", &FCommand::PauseClip).Register(*Reflect));
    CHECK(TReflectTypeBuilder<FObservation>("ReplayObservation")
        .Field("Tick", &FObservation::Tick).Field("FixedSteps", &FObservation::FixedSteps)
        .Field("Pending", &FObservation::Pending).Field("Origin", &FObservation::Origin)
        .Field("X", &FObservation::X).Field("Speed", &FObservation::Speed)
        .Field("PathCost", &FObservation::PathCost).Field("Action", &FObservation::Action)
        .Field("Revision", &FObservation::Revision).Field("ClipTime", &FObservation::ClipTime)
        .Field("Sprite", &FObservation::Sprite).Field("ActorId", &FObservation::ActorId).Register(*Reflect));
    CHECK(RegisterReplay<FTape>(*Reflect));
    const bool Passed = Run(*Archive);
    CHECK(UnregisterReplay<FTape>(*Reflect));
    CHECK(Reflect->UnregisterType(TypeToken<FObservation>()));
    CHECK(Reflect->UnregisterType(TypeToken<FCommand>()));
    return Passed;
}

class FGameplayReplayTests final : public FEngineBase
{
    int OnRun() override { return Test() ? 0 : 1; }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FGameplayReplayTests)
