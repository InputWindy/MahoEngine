// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/EngineBase.h>

#include <array>
#include <cmath>
#include <cstdio>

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
struct TAllTraits : TGameplayTraits<Dim, EGameType::Generic>
{
    static constexpr bool bUsePhysics = true;
    static constexpr bool bUseNavigation = true;
    static constexpr bool bUseAI = true;
    static constexpr bool bUseAnimation = true;
    static constexpr double DefaultFixedDt = 0.125;
    static constexpr ELwcPolicyType DefaultLwcPolicy = ELwcPolicyType::TileRebase;
};

template<ESpaceDimType Dim>
using TGame = TGameplayFramework<Dim, EGameType::Generic, TAllTraits<Dim>>;

struct FProbe final : IGameplayFeature
{
    unsigned Fixed = 0;
    unsigned Frames = 0;
    bool Valid = true;
    bool Detached = false;
    bool Overflow = false;
    FVec3d Delta{};

    std::string_view GetName() const noexcept override { return "WorldProbe"; }

    bool OnAttach(const FGameplayContext& Ctx) override
    {
        return Ctx.Physics && Ctx.Navigation && Ctx.AI && Ctx.Animation && Ctx.Registry;
    }

    void OnFixedTick(const FGameplayTickContext& Ctx) override
    {
        ++Fixed;
        const auto* Clock = Ctx.Registry->GetSingleton<FSimulationClock>();
        Valid &= Clock && Clock->FixedStepCount == Ctx.SubStepIndex + 1 &&
                 Clock->FrameNumber == Ctx.Clock->FrameNumber && Ctx.StepDeltaTime == 0.125;
    }

    void OnTick(const FGameplayTickContext& Ctx) override
    {
        ++Frames;
        Valid &= Ctx.Physics && Ctx.Navigation && Ctx.AI && Ctx.Animation;
        Overflow = Ctx.bRebaseOverflowed;
        Delta = Ctx.OriginRebaseDelta;
    }

    void OnDetach(const FGameplayContext& Ctx) noexcept override
    {
        Detached = Ctx.Physics && Ctx.Navigation && Ctx.AI && Ctx.Animation && Ctx.Registry;
    }
};

bool WorldCounts(std::size_t Expected)
{
    auto Ecs = GetECSService();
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
    FProbe Probe;
    TGame<Dim> A, B;
    CHECK(A.Tick({}) == EResult::NotInitialized);
    CHECK(A.AttachExternalFeature(&Probe));
    CHECK(A.Initialize({"Primary"}) && B.Initialize({"Other"}) && WorldCounts(2));
    CHECK(A.GetPhysics()->GetDimension() == Dim && A.GetNavigation()->GetDimension() == Dim);
    CHECK(A.GetAI()->GetDimension() == Dim && A.GetAnimation()->GetDimension() == Dim);
    const auto Entity = A.GetRegistry().CreateEntity();
    const auto OtherEntity = B.GetRegistry().CreateEntity();
    CHECK(!A.GetRegistry().IsAlive(OtherEntity) && !B.GetRegistry().IsAlive(Entity));

    FPhysicsBodyDesc Body{};
    Body.GravityScale = 0;
    Body.State.LinearVelocity = {4, 0, 0};
    const auto Moving = A.GetPhysics()->CreateBody(Body);
    const auto OtherBody = B.GetPhysics()->CreateBody(Body);
    CHECK(Moving.IsValid() && OtherBody.IsValid());
    const auto Agent = AddAgent(*A.GetAI());
    const auto OtherAgent = AddAgent(*B.GetAI());
    CHECK(Agent.IsValid() && OtherAgent.IsValid());
    const auto Player = A.GetAnimation()->CreateInstance(A.GetAnimation()->RegisterClip({1, {}, {}, Sprites}));
    const auto OtherPlayer = B.GetAnimation()->CreateInstance(B.GetAnimation()->RegisterClip({1, {}, {}, Sprites}));
    CHECK(Player.IsValid() && OtherPlayer.IsValid());

    const auto Point = [](double X, double Y)
    {
        if constexpr (Dim == D3) { return FVec3d{X, 3, Y}; }
        return FVec3d{X, Y, Dim == D2 ? 0.0 : 3.0};
    };
    const FNavAreaTriangle Floor[] = {{Point(0, 0), Point(4, 0), Point(0, 4)}};
    CHECK(A.GetNavigation()->ReplaceSurface(Floor) == ENavResult::Success);
    CHECK(B.GetNavigation()->ReplaceSurface(Floor) == ENavResult::Success);
    FNavPathResult Route;
    CHECK(A.GetNavigation()->FindPath(Point(1, 1), Point(2, 1), 1, Route));

    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.25;
    Frame.FocusWorldPos = {8192, 0, 0};
    CHECK(A.Tick(Frame) == EResult::Success && A.GetLastTickResult() == EResult::Success);
    CHECK(Probe.Valid && Probe.Fixed == 2 && Probe.Frames == 1 && Probe.Delta.X == 8192);
    CHECK(A.GetClock().ElapsedTime == 0.25 && A.GetClock().FixedStepCount == 2);
    CHECK(B.GetClock().ElapsedTime == 0);
    FPhysicsBodyState State{};
    CHECK(A.GetPhysics()->GetBodyState(Moving, State) && State.Position.X == -8191);
    CHECK(A.GetNavigation()->FindPath(Point(1, 1) - Probe.Delta, Point(2, 1) - Probe.Delta, 1, Route));
    FAIDecision Decision{};
    FAnimPlaybackState Playback{};
    CHECK(A.GetAI()->GetDecision(Agent, Decision) && Decision.Action == 40);
    CHECK(A.GetAnimation()->GetPlayback(Player, Playback) && Playback.SpriteFrame == 20);

    // More external rebases than the event ring retains. The final update does
    // not move the origin, so consuming only events emitted in Tick would miss it.
    for (int I = 2; I <= 72; ++I)
    {
        Frame.FocusWorldPos.X = 8192.0 * I;
        CHECK(A.GetOriginTracker().Update(Frame.FocusWorldPos));
    }
    Frame.FrameNumber = 2;
    Frame.DeltaTime = 0;
    CHECK(A.Tick(Frame) == EResult::Success && Probe.Overflow);
    CHECK(Probe.Delta.X == 8192.0 * 71 && Probe.Fixed == 2 && Probe.Frames == 2);
    CHECK(A.GetPhysics()->GetBodyState(Moving, State) && State.Position.X == 1 - Frame.FocusWorldPos.X);
    CHECK(A.GetNavigation()->FindPath(Point(1, 1) - Frame.FocusWorldPos,
        Point(2, 1) - Frame.FocusWorldPos, 1, Route));
    A.Shutdown();
    CHECK(Probe.Detached && WorldCounts(1));
    CHECK(B.GetRegistry().IsAlive(OtherEntity));
    CHECK(B.GetPhysics()->GetBodyState(OtherBody, State) && State.Position.X == 0);
    CHECK(B.GetAI()->GetDecision(OtherAgent, Decision) && Decision.Action == 30);
    CHECK(B.GetAnimation()->GetPlayback(OtherPlayer, Playback) && Playback.SpriteFrame == 10);
    CHECK(B.GetNavigation()->FindPath(Point(1, 1), Point(2, 1), 1, Route));
    Frame.FocusWorldPos = {};
    Frame.DeltaTime = 0.25;
    CHECK(B.Tick(Frame) == EResult::Success);
    CHECK(B.GetPhysics()->GetBodyState(OtherBody, State) && State.Position.X == 1);
    CHECK(B.GetAI()->GetDecision(OtherAgent, Decision) && Decision.Action == 40);
    CHECK(B.GetAnimation()->GetPlayback(OtherPlayer, Playback) && Playback.SpriteFrame == 20);
    B.Shutdown();
    return WorldCounts(0);
}

bool TestFailure(EResult Expected, float GravityScale, double FocusX, unsigned CompletedSteps)
{
    FProbe Probe;
    TGame<D3> Game;
    CHECK(Game.AttachExternalFeature(&Probe) && Game.Initialize({"Fault"}));
    FPhysicsBodyDesc Desc{};
    Desc.GravityScale = GravityScale;
    const auto Body = Game.GetPhysics()->CreateBody(Desc);
    CHECK(Body.IsValid());
    const auto Agent = AddAgent(*Game.GetAI());
    auto* Anim = Game.GetAnimation();
    const auto Instance = Anim->CreateInstance(Anim->RegisterClip({1, {}, {}, Sprites}));
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.5;
    Frame.FocusWorldPos.X = FocusX;
    CHECK(Game.Tick(Frame) == Expected && Game.GetLastTickResult() == Expected);
    CHECK(Probe.Valid && Probe.Fixed == CompletedSteps && Probe.Frames == 0);
    CHECK(Game.GetClock().FixedStepCount == CompletedSteps);
    const auto* Published = Game.GetRegistry().GetSingleton<FSimulationClock>();
    CHECK(Published && Published->FixedStepCount == CompletedSteps);
    if (!CompletedSteps) { CHECK(Published->ElapsedTime == 0 && Game.GetClock().ElapsedTime == 0); }
    FAIDecision Decision{};
    FAnimPlaybackState Play{};
    CHECK(Game.GetAI()->GetDecision(Agent, Decision) && Decision.Action == 30);
    CHECK(Anim->GetPlayback(Instance, Play) && Play.TimeSeconds == 0);
    CHECK(Game.GetPhysics()->DestroyBody(Body));
    Frame.FocusWorldPos = {};
    CHECK(Game.Tick(Frame) == Expected && Probe.Fixed == CompletedSteps && Probe.Frames == 0);
    Game.Shutdown();
    CHECK(Probe.Detached && WorldCounts(0));
    CHECK(Game.Initialize({"Restarted"}) && Game.GetOriginTracker().GetState().Origin == FVec3d{});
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
        if (!TestFailure(EResult::PhysicsStepFailed, 1e21f, 0, 0) ||
            !TestFailure(EResult::PhysicsStepFailed, 1e19f, 0, 1) ||
            !TestFailure(EResult::PhysicsShiftFailed, 0, 1e25, 0) ||
            !TestFailure(EResult::NavigationShiftFailed, 0, 1e14, 0)) { return 1; }
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FWorldBackendsTests)
