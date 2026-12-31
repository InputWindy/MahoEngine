// Copyright (c) 2026 Maho Engine contributors.
#include <AIFeature/AIFeature.h>
#include <AnimationFeature/AnimationFeature.h>
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <NavigationFeature/NavigationFeature.h>
#include <PhysicsFeature/PhysicsFeature.h>
#include <Runtime/EngineBase.h>
#include <SceneFeature/SceneFeature.h>

#include <cstdio>
#include <string_view>

namespace
{
using namespace Maho;
using EResult = EGameplayTickResult;
#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "WorldBackends line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

constexpr auto D2 = ESpaceDimType::Space2D;
constexpr auto D25 = ESpaceDimType::Space2_5D;
constexpr auto D3 = ESpaceDimType::Space3D;

template<ESpaceDimType Dim>
using TAllPolicy = TComposeGameplayPolicy<
    GameplayPolicyMixins::TSpace<Dim>, GameplayPolicyMixins::TFixedStep<8>>;

struct FWorldFeatures
{
    FPhysicsFeature Physics;
    FNavigationFeature Navigation;
    FAIFeature AI;
    FAnimationFeature Animation;

    bool Ready() const
    {
        return Physics.GetWorld() && Navigation.GetWorld() && AI.GetWorld() && Animation.GetWorld();
    }
};

struct FProbe final : IGameplayFeature
{
    explicit FProbe(const FWorldFeatures& InFeatures) : Features(InFeatures) {}
    const FWorldFeatures& Features;
    unsigned Fixed = 0;
    unsigned Frames = 0;
    bool Valid = true;
    bool Detached = false;
    bool Overflow = false;
    FVec3d Delta{};

    std::string_view GetName() const noexcept override { return "WorldProbe"; }

    std::int32_t GetOrder() const noexcept override { return 100; }

    bool OnAttach(const FGameplayContext& Ctx) override
    {
        return Features.Ready() && Ctx.Registry;
    }

    void OnFixedTick(const FGameplayTickContext& Ctx) override
    {
        ++Fixed;
        const auto* Clock = Ctx.Registry->GetSingleton<FSimulationClock>();
        Valid &= Clock && Clock->FixedStepCount == Ctx.SubStepIndex &&
                 Clock->CompletedFixedSteps == Fixed - 1 &&
                 Clock->FrameNumber == Ctx.Clock->FrameNumber && Ctx.StepDeltaTime == 0.125;
    }

    void OnTick(const FGameplayTickContext& Ctx) override
    {
        ++Frames;
        Valid &= Features.Ready();
        Overflow = Ctx.bRebaseOverflowed;
        Delta = Ctx.OriginRebaseDelta;
    }

    void OnDetach(const FGameplayContext& Ctx) noexcept override
    {
        Detached = Features.Ready() && Ctx.Registry;
    }
};

template<ESpaceDimType Dim>
struct TFixture
{
    FWorldFeatures Features;
    using FGame = TGameplayFramework<TAllPolicy<Dim>>;
    using FScene = TSceneFeatureFor<FGame>;
    FScene Scene{FSceneFeatureDesc{.OriginPolicy = ELwcPolicyType::TileRebase}};
    FProbe Probe{Features};
    FGame Game;

    bool Initialize(const char* Name)
    {
        return Game.AttachExternalFeature(&Scene)
            && Game.AttachExternalFeature(&Features.Physics)
            && Game.AttachExternalFeature(&Features.Navigation)
            && Game.AttachExternalFeature(&Features.AI)
            && Game.AttachExternalFeature(&Features.Animation)
            && Game.AttachExternalFeature(&Probe)
            && Game.Initialize({Name});
    }
};

bool WorldCounts(std::size_t Expected)
{
    auto Ecs = GetService<IECSRegistryFactory>();
    auto Physics = GetPhysicsService();
    auto Nav = GetNavigationService();
    auto AI = GetAIService();
    auto Animation = GetAnimationService();
    return Ecs && Physics && Nav && AI && Animation &&
        Ecs->GetRegistryCount() == Expected && Physics->GetWorldCount() == Expected &&
        Nav->GetWorldCount() == Expected && AI->GetWorldCount() == Expected &&
        Animation->GetWorldCount() == Expected;
}

constexpr FAnimSpriteKey Sprites[] = {{0, 10}, {0.25f, 20}};

FAIAgentHandle AddAgent(IAIWorld& World)
{
    const FAITransition Rules[] = {{1, 1, 0, 0.25}};
    const FAIStateDesc States[] = {{30, Rules}, {40, {}}};
    return World.CreateAgent(World.CreateProgram(States), 1);
}

template<ESpaceDimType Dim>
bool TestWorlds()
{
    TFixture<Dim> First, Other;
    auto& A = First.Game;
    auto& B = Other.Game;
    auto& Probe = First.Probe;
    auto& Primary = First.Features;
    auto& Secondary = Other.Features;
    CHECK(A.Tick({}) == EResult::NotInitialized);
    CHECK(First.Initialize("Primary") && Other.Initialize("Other") && WorldCounts(2));
    CHECK(Primary.Physics.GetWorld()->GetDimension() == Dim && Primary.Navigation.GetWorld()->GetDimension() == Dim);
    CHECK(Primary.AI.GetWorld()->GetDimension() == Dim && Primary.Animation.GetWorld()->GetDimension() == Dim);
    const auto Entity = A.GetRegistry().CreateEntity();
    const auto OtherEntity = B.GetRegistry().CreateEntity();
    CHECK(!A.GetRegistry().IsAlive(OtherEntity) && !B.GetRegistry().IsAlive(Entity));

    FPhysicsBodyDesc Body{};
    Body.GravityScale = 0;
    Body.State.LinearVelocity = {4, 0, 0};
    const auto Moving = Primary.Physics.GetWorld()->CreateBody(Body);
    const auto OtherBody = Secondary.Physics.GetWorld()->CreateBody(Body);
    CHECK(Moving.IsValid() && OtherBody.IsValid());
    const auto Agent = AddAgent(*Primary.AI.GetWorld());
    const auto OtherAgent = AddAgent(*Secondary.AI.GetWorld());
    CHECK(Agent.IsValid() && OtherAgent.IsValid());
    const auto AddPlayer = [](IAnimationWorld& Animation)
    {
        return Animation.CreateInstance(Animation.RegisterClip({1, {}, {}, Sprites}));
    };
    const auto Player = AddPlayer(*Primary.Animation.GetWorld());
    const auto OtherPlayer = AddPlayer(*Secondary.Animation.GetWorld());
    CHECK(Player.IsValid() && OtherPlayer.IsValid());

    const auto Point = [](double X, double Y)
    {
        if constexpr (Dim == D3) { return FVec3d{X, 3, Y}; }
        else { return FVec3d{X, Y, Dim == D2 ? 0.0 : 3.0}; }
    };
    const FNavAreaTriangle Floor[] = {{Point(0, 0), Point(4, 0), Point(0, 4)}};
    CHECK(Primary.Navigation.GetWorld()->ReplaceSurface(Floor) == ENavResult::Success);
    CHECK(Secondary.Navigation.GetWorld()->ReplaceSurface(Floor) == ENavResult::Success);
    FNavPathResult Route;
    CHECK(Primary.Navigation.GetWorld()->FindPath(Point(1, 1), Point(2, 1), 1, Route));

    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.25;
    Frame.FocusWorldPos = {8192, 0, 0};
    CHECK(A.Tick(Frame) == EResult::Success && A.GetLastTickResult() == EResult::Success);
    CHECK(Probe.Valid && Probe.Fixed == 2 && Probe.Frames == 1 && Probe.Delta.X == 8192);
    CHECK(A.GetClock().ElapsedTime == 0.25 && A.GetClock().FixedStepCount == 2);
    CHECK(B.GetClock().ElapsedTime == 0);
    FPhysicsBodyState State{};
    CHECK(Primary.Physics.GetWorld()->GetBodyState(Moving, State) && State.Position.X == -8191);
    CHECK(Primary.Navigation.GetWorld()->FindPath(Point(1, 1) - Probe.Delta, Point(2, 1) - Probe.Delta, 1, Route));
    FAIDecision Decision{};
    FAnimPlaybackState Playback{};
    CHECK(Primary.AI.GetWorld()->GetDecision(Agent, Decision) && Decision.Action == 40);
    CHECK(Primary.Animation.GetWorld()->GetPlayback(Player, Playback) && Playback.SpriteFrame == 20);

    // More external rebases than the event ring retains. The final update does
    // not move the origin, so consuming only events emitted in Tick would miss it.
    for (int I = 2; I <= 72; ++I)
    {
        Frame.FocusWorldPos.X = 8192.0 * I;
        CHECK(First.Scene.GetOriginTracker().Update(Frame.FocusWorldPos));
    }
    Frame.FrameNumber = 2;
    Frame.DeltaTime = 0;
    CHECK(A.Tick(Frame) == EResult::Success && Probe.Overflow);
    CHECK(Probe.Delta.X == 8192.0 * 71 && Probe.Fixed == 2 && Probe.Frames == 2);
    CHECK(Primary.Physics.GetWorld()->GetBodyState(Moving, State) && State.Position.X == 1 - Frame.FocusWorldPos.X);
    CHECK(Primary.Navigation.GetWorld()->FindPath(Point(1, 1) - Frame.FocusWorldPos,
        Point(2, 1) - Frame.FocusWorldPos, 1, Route));
    A.Shutdown();
    CHECK(Probe.Detached && WorldCounts(1));
    CHECK(B.GetRegistry().IsAlive(OtherEntity));
    CHECK(Secondary.Physics.GetWorld()->GetBodyState(OtherBody, State) && State.Position.X == 0);
    CHECK(Secondary.AI.GetWorld()->GetDecision(OtherAgent, Decision) && Decision.Action == 30);
    CHECK(Secondary.Animation.GetWorld()->GetPlayback(OtherPlayer, Playback) && Playback.SpriteFrame == 10);
    CHECK(Secondary.Navigation.GetWorld()->FindPath(Point(1, 1), Point(2, 1), 1, Route));
    Frame.FocusWorldPos = {};
    Frame.DeltaTime = 0.25;
    CHECK(B.Tick(Frame) == EResult::Success);
    CHECK(Secondary.Physics.GetWorld()->GetBodyState(OtherBody, State) && State.Position.X == 1);
    CHECK(Secondary.AI.GetWorld()->GetDecision(OtherAgent, Decision) && Decision.Action == 40);
    CHECK(Secondary.Animation.GetWorld()->GetPlayback(OtherPlayer, Playback) && Playback.SpriteFrame == 20);
    B.Shutdown();
    return WorldCounts(0);
}

bool TestFailure(EResult Expected, std::string_view FailedFeature, float GravityScale, double FocusX, unsigned CompletedSteps)
{
    TFixture<D3> Fault;
    auto& Game = Fault.Game;
    auto& Probe = Fault.Probe;
    CHECK(Fault.Initialize("Fault"));
    FPhysicsBodyDesc Desc{};
    Desc.GravityScale = GravityScale;
    const auto Body = Fault.Features.Physics.GetWorld()->CreateBody(Desc);
    CHECK(Body.IsValid());
    const auto Agent = AddAgent(*Fault.Features.AI.GetWorld());
    auto* Anim = Fault.Features.Animation.GetWorld();
    const auto Instance = Anim->CreateInstance(Anim->RegisterClip({1, {}, {}, Sprites}));
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.5;
    Frame.FocusWorldPos.X = FocusX;
    CHECK(Game.Tick(Frame) == Expected && Game.GetLastTickResult() == Expected);
    CHECK(Game.GetFailedFeatureName() == FailedFeature);
    CHECK(Probe.Valid && Probe.Fixed == CompletedSteps && Probe.Frames == 0);
    CHECK(Game.GetClock().FixedStepCount == CompletedSteps);
    const auto* Published = Game.GetRegistry().GetSingleton<FSimulationClock>();
    CHECK(Published && Published->FixedStepCount == CompletedSteps);
    CHECK(Published->CompletedFixedSteps == CompletedSteps);
    const bool Admitted = Expected == EResult::FixedStepFailed;
    CHECK(Published->ElapsedTime == (Admitted ? Frame.DeltaTime : 0));
    CHECK(Published->PendingFixedTime + Published->FixedTime() == Published->ElapsedTime);
    CHECK(Game.GetTickProgress().CompletedTick == 0 &&
          Game.GetTickProgress().Phase == (Admitted ? EGameplayPhase::FixedStep : EGameplayPhase::Origin));
    FAIDecision Decision{};
    FAnimPlaybackState Play{};
    CHECK(Fault.Features.AI.GetWorld()->GetDecision(Agent, Decision) && Decision.Action == 30);
    CHECK(Anim->GetPlayback(Instance, Play) && Play.TimeSeconds == 0);
    CHECK(Fault.Features.Physics.GetWorld()->DestroyBody(Body));
    Frame.FocusWorldPos = {};
    CHECK(Game.Tick(Frame) == Expected && Probe.Fixed == CompletedSteps && Probe.Frames == 0);
    Game.Shutdown();
    CHECK(Probe.Detached && WorldCounts(0));
    CHECK(Fault.Initialize("Restarted") && Fault.Scene.GetOriginTracker().GetState().Origin == FVec3d{});
    CHECK(Game.Tick(Frame) == EResult::Success && Game.GetClock().FixedStepCount == 4);
    Game.Shutdown();
    return WorldCounts(0);
}

class FWorldBackendsTests final : public FEngineBase
{
    int OnRun() override
    {
        if (!TestWorlds<D2>() || !TestWorlds<D25>() || !TestWorlds<D3>()) { return 1; }
        // The default solver rejects non-finite squared velocity. The smaller
        // multiplier permits one complete step before the second one rolls back.
        if (!TestFailure(EResult::FixedStepFailed, "Physics", 1e21f, 0, 0) ||
            !TestFailure(EResult::FixedStepFailed, "Physics", 1e19f, 0, 1) ||
            !TestFailure(EResult::OriginShiftFailed, "Physics", 0, 1e25, 0) ||
            !TestFailure(EResult::OriginShiftFailed, "Navigation", 0, 1e14, 0)) { return 1; }
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FWorldBackendsTests)
