// Copyright (c) 2026 Maho Engine contributors.
// Two rooms share a mechanism and projection plan. Each has its own clock,
// pressure plates, confirmed state and read-only consumers.
#include "GameplayTimeline.h"
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>

namespace
{
using namespace Maho;
using namespace Maho::Compute;
using FPolicy = TComposeGameplayPolicy<GameplayPolicyMixins::TFixedStep<60>>;
using FGame = TGameplayFramework<FPolicy>;

void Check(bool Ok, const char* Message)
{
    if (!Ok) throw std::runtime_error(Message);
}

struct FSwitch
{
    unsigned Sequence{};
    bool Open{};
};

struct FGate
{
    int ClearanceMm{};
    unsigned Applied{};
    bool Opening{};
};

FGate Move(FGate Gate, const FSwitch& Signal)
{
    if (Signal.Sequence)
    {
        Check(Signal.Sequence == Gate.Applied + 1, "missing or repeated pressure plate event");
        Gate.Applied = Signal.Sequence;
        Gate.Opening = Signal.Open;
    }
    // 1.2 m/s at the world's fixed 60 Hz.
    Gate.ClearanceMm = std::clamp(Gate.ClearanceMm + (Gate.Opening ? 20 : -20), 0, 100);
    return Gate;
}

struct FProjection { int FloorY, PixelsPerMm; };
struct FMechanism
{
    FGraph Plan;
    TResourceRef<FGate> Previous = Plan.Input<FGate>("Gate");
    TResourceRef<FSwitch> Signal = Plan.Input<FSwitch>("Pressure plate");
    TResourceRef<FGate> Next = Plan.Evolve("Move gate", Previous, Move, Signal);
    TResourceRef<int> Height = Plan.Map("Clearance", [](const FGate& Gate) { return Gate.ClearanceMm; }, Previous);
    TResourceRef<bool> Passable = Plan.Map("Can robot cross", [](int Mm) { return Mm >= 40; }, Height);
    TResourceRef<FProjection> Camera = Plan.Input<FProjection>("Camera", true);
    TResourceRef<int> Bottom = Plan.Map("Gate bottom", [](int Mm, FProjection View) {
        return View.FloorY - Mm * View.PixelsPerMm;
    }, Height, Camera);

    FMechanism()
    {
        std::string Error;
        if (!Plan.Compile(Error)) throw std::runtime_error(Error);
    }
};

// A second feature can reject a substep after the gate has produced a
// candidate. The failure is injected outside the pure computation.
class FStepGuard final : public IGameplayFeature
{
public:
    std::string_view GetName() const noexcept override { return "StepGuard"; }
    std::int32_t GetOrder() const noexcept override { return 100; }
    void OnFixedTick(const FGameplayTickContext& Context) override
    {
        if (Context.UserFrameData && Context.SubStepIndex == *static_cast<const unsigned*>(Context.UserFrameData))
            Context.Fail();
    }
};

struct FObservation
{
    bool CanCross{};
    int MainY{}, DetailY{};
    std::size_t Tasks{};
};

class FRoom
{
    using FTimeline = ComputeWorld::TGameplayTimeline<FGate, FSwitch>;
    const FMechanism& Mechanism;
    std::string Name;
    FTimeline Timeline;
    FInstance Readers;
    TSample<FGate> Published;
    FGame Game; // Destroy before the externally owned timeline.

    void Attach()
    {
        Check(Game.AttachExternalFeature(&Timeline) && Game.AddFeature<FStepGuard>() && Game.Initialize({Name}),
            "gameplay world initialization");
    }

public:
    FRoom(const FMechanism& InMechanism, std::string InName, FTimeline::FSource Source)
        : Mechanism(InMechanism), Name(std::move(InName)),
          Timeline(Mechanism.Plan, Mechanism.Previous, Mechanism.Signal, Mechanism.Next,
              {std::make_shared<const FGate>(), 1, 0}, std::move(Source))
    {
        Attach();
        Check(Timeline.Publish(Game, Published), "initial observation");
    }

    const TSample<FGate>& Snapshot() const { return Published; }

    void Advance(FTaskSystem& Tasks, double Seconds, bool RejectSecondStep = false)
    {
        const auto Old = Published;
        unsigned Reject = 1;
        FGameplayFrameParams Frame;
        Frame.FrameNumber = Tasks.Frame();
        Frame.DeltaTime = Seconds;
        Frame.Tasks = &Tasks;
        Frame.bWaitTasksAtFrameEnd = false;
        Frame.UserFrameData = RejectSecondStep ? &Reject : nullptr;
        auto Result = Game.Tick(Frame);
        if (RejectSecondStep)
        {
            Check(Result == EGameplayTickResult::FixedStepFailed && Game.GetFailedFeatureName() == "StepGuard" &&
                  Game.GetClock().FixedStepCount == 1, "wrong completed prefix");
            Check(!Timeline.Publish(Game, Published) && Published.Value == Old.Value, "failed frame escaped");
            // The successful prefix belongs to the simulation. Retry only its
            // outstanding fixed time, including the fractional remainder.
            Frame.DeltaTime = Game.GetClock().PendingFixedTime;
            Frame.UserFrameData = nullptr;
            Check(Timeline.PrepareRestart(Game), "failed to recover completed steps");
            Game.Shutdown();
            Readers.Reset();
            Attach();
            Result = Game.Tick(Frame);
        }
        Check(Result == EGameplayTickResult::Pending && !Timeline.Publish(Game, Published) &&
              Published.Value == Old.Value, "pending result visible");
        Check(Game.FinishTick() == EGameplayTickResult::Success && Timeline.Publish(Game, Published),
            "gameplay completion barrier");
    }

    FObservation Read(FTaskSystem& Tasks, bool Display)
    {
        // No AdvanceFrom and no transition demand. Both readers share the
        // exact sample handed out by Gameplay, even on frames with no steps.
        FRun Run(Mechanism.Plan, Readers);
        const FSampleTime Time{Published.Step, 0};
        Check(Run.BindSample(Mechanism.Previous, Published, Time) &&
              Run.Request({Mechanism.Passable, 0, Time, EDeadline::Host}), "gameplay demand");
        if (Display)
        {
            Check(Run.Bind(Mechanism.Camera, 1, FProjection{200, 1}, 1) &&
                  Run.Bind(Mechanism.Camera, 1, FProjection{400, 2}, 2) &&
                  Run.Require(Mechanism.Bottom, 1) && Run.Require(Mechanism.Bottom, 2), "display demands");
        }
        if (!ScheduleCPU(Run, Tasks)) throw std::runtime_error(Run.Error());
        const auto CanCross = Run.Get<bool>(Mechanism.Passable);
        Check(CanCross && Run.ActualStep(Mechanism.Passable) == Published.Step &&
              !Run.Explain(Mechanism.Next) && !Run.Explain(Mechanism.Signal), "read advanced simulation");
        FObservation Result{*CanCross, 0, 0, Run.Stats().Tasks};
        if (Display)
        {
            const auto Main = Run.Get<int>(Mechanism.Bottom, 1);
            const auto Detail = Run.Get<int>(Mechanism.Bottom, 2);
            Check(Main && Detail, "missing view");
            Result.MainY = *Main;
            Result.DetailY = *Detail;
        }
        else Check(!Run.Explain(Mechanism.Bottom, 1) && !Run.Explain(Mechanism.Camera, 1), "unused display evaluated");
        Check(Run.Commit(), "failed to preserve read-only computation");
        return Result;
    }
};

class FComputeWorldSample final : public FEngineBase
{
    int OnRun() override try
    {
        const FMechanism Plan;
        FRoom A(Plan, "A", [](std::uint64_t Step) {
            if (Step == 1) return FSwitch{1, true};
            if (Step == 3) return FSwitch{2, false};
            if (Step == 5) return FSwitch{3, true};
            return FSwitch{};
        });
        FRoom B(Plan, "B", [](std::uint64_t Step) {
            if (Step == 4) return FSwitch{1, true};
            if (Step == 7) return FSwitch{2, false};
            return FSwitch{};
        });
        const auto Initial = A.Snapshot();
        auto& Tasks = TaskSystem();
        struct FFrame { int Units; std::uint64_t Step; int AHeight, BHeight; unsigned AEvents, BEvents; };
        constexpr FFrame Frames[] = {
            {1, 0, 0, 0, 0, 0}, {3, 1, 20, 0, 1, 0}, {13, 4, 0, 20, 2, 1},
            {3, 5, 20, 40, 3, 1}, {2, 5, 20, 40, 3, 1}, {10, 8, 80, 20, 3, 2}
        };
        for (const auto& Frame : Frames)
        {
            Tasks.Advance(Tasks.Frame() + 1);
            const double Dt = Frame.Units / 240.0;
            A.Advance(Tasks, Dt, Frame.Step == 4);
            B.Advance(Tasks, Dt);
            Check(A.Snapshot().Step == Frame.Step && B.Snapshot().Step == Frame.Step, "wrong completed step");
            Check(A.Snapshot().Value->ClearanceMm == Frame.AHeight && B.Snapshot().Value->ClearanceMm == Frame.BHeight &&
                  A.Snapshot().Value->Applied == Frame.AEvents && B.Snapshot().Value->Applied == Frame.BEvents,
                  "world isolation or event count");
            const auto Main = A.Read(Tasks, true);
            const auto Headless = B.Read(Tasks, false);
            Check(Main.CanCross == (Frame.AHeight >= 40) && Headless.CanCross == (Frame.BHeight >= 40) &&
                  Main.MainY == 200 - Frame.AHeight && Main.DetailY == 400 - 2*Frame.AHeight, "reader mismatch");
            Check(!A.Read(Tasks, true).Tasks && !B.Read(Tasks, false).Tasks, "repeated observations dispatched work");
            std::printf("Compute.World step=%llu A=%dmm B=%dmm main=%d detail=%d\n",
                static_cast<unsigned long long>(Frame.Step), Frame.AHeight, Frame.BHeight, Main.MainY, Main.DetailY);
        }
        Check(Initial.Step == 0 && !Initial.Value->Applied && !Initial.Value->ClearanceMm, "snapshot changed in place");
        std::puts("Compute.World PASS worlds=2 frames=6 steps=8 retry=1 events=3,2");
        return 0;
    }
    catch (const std::exception& E)
    {
        std::fprintf(stderr, "Compute.World: %s\n", E.what());
        return 1;
    }
};
}

MAHO_IMPLEMENT_ENGINE(FComputeWorldSample)
