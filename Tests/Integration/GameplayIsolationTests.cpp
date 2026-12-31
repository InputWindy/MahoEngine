// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include "GameplayStorageCases.h"
#include <GameplayFramework/GameplayFramework.h>
#include <GameplayFramework/GameplayReplay.h>
#include <Runtime/EngineBase.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>

#if __has_include(<SceneComponent/SceneComponents.h>) || __has_include(<SceneFeature/SceneFeature.h>) || __has_include(<Physics/IPhysics.h>)
#error The bare gameplay framework must not pull in domain contracts
#endif

namespace
{
using namespace Maho;
using FGame = TGameplayWorld<ESpaceDimType::Space3D>;

#define CHECK(Cond) do { if (!(Cond)) { std::fprintf(stderr, "Isolation %d: %s\n", __LINE__, #Cond); return false; } } while (false)

struct FValue { int N = 0; };
struct FTrace
{
    std::array<int, 8> Order{};
    int Used = 0;
    bool Valid = true;
};

class FProbe final : public IGameplayFeature
{
public:
    FProbe(FTrace& InTrace, int Id, bool Accept = true) : Trace(InTrace), Key(Id), Allowed(Accept) {}
    std::string_view GetName() const noexcept override { return "Probe"; }
    std::int32_t GetOrder() const noexcept override { return Key; }
    bool OnAttach(const FGameplayContext& Ctx) override
    {
        Trace.Order[Trace.Used++] = Key;
        return Allowed && Ctx.Registry && Ctx.Registry->RegisterComponent<FValue>();
    }
    void OnDetach(const FGameplayContext& Ctx) noexcept override
    {
        Trace.Valid &= Ctx.Registry && Ctx.Registry->IsComponentRegistered<FValue>();
        Trace.Order[Trace.Used++] = -Key;
    }
private:
    FTrace& Trace;
    int Key;
    bool Allowed;
};

class FAsyncProbe final : public IGameplayFeature
{
public:
    std::string_view GetName() const noexcept override { return "Work"; }
    void OnBeginFrame(const FGameplayTickContext& Ctx) override
    {
        if (Completed.load() != Scheduled) { Ctx.Fail(); }
    }
    void OnTick(const FGameplayTickContext& Ctx) override
    {
        const auto Step = ++Scheduled;
        if (!Ctx.Tasks->AddTask("World.Complete", [this, Step](FTaskBuilder&)
        {
            return [this, Step] { Completed.store(Step); };
        }).IsValid()) { Ctx.Fail(); }
    }
    void OnDetach(const FGameplayContext&) noexcept override { Drained = Completed.load() == Scheduled; }
    std::atomic<int> Completed{0};
    int Scheduled = 0;
    bool Drained = false;
};

bool Exercise(FTaskSystem& Tasks)
{
    auto Factory = GetService<IECSRegistryFactory>();
    CHECK(Factory && Factory->GetRegistryCount() == 0);
    FTrace Trace;
    FAsyncProbe Work;
    FGame Game;
    CHECK(Game.Initialize() && Game.GetFeatureCount() == 0);
    CHECK(TestGameplayStorageCases(Game.GetRegistry()));
    Game.GetRegistry().Clear();
    CHECK(Game.GetRegistry().CreateEntity(FValue{1}, FSimulationClock{}).IsValid());
    std::vector<FEntityChunkView> Chunks;
    std::as_const(Game.GetRegistry()).Query().WithAll<FValue>().CollectChunks(Chunks);
    CHECK(Chunks.size() == 1 && Chunks[0].ReadColumn<FValue>().size() == 1);
    CHECK(Chunks[0].WriteColumn<FValue>().empty() && Chunks[0].ReadColumn<FSimulationClock>().empty());
    CHECK(Chunks[0].WriteColumn<FSimulationClock>().empty());
    CHECK(Game.Tick({}) == EGameplayTickResult::Success);
    Tasks.Advance(1);
    std::atomic<bool> Limited{false};
    const auto ReadOnly = Game.GetRegistry().Query().ScheduleChunk<TRead<FValue>>(Tasks, "Isolation.Read",
        [&](const FEntityChunkView& Chunk, TReadSpan<FValue> Values)
        {
            Limited = Values.size() == 1 && Values[0].N == 1 && Chunk.WriteColumn<FValue>().empty()
                && Chunk.ReadColumn<FSimulationClock>().empty() && Chunk.WriteColumn<FSimulationClock>().empty();
        });
    CHECK(ReadOnly.IsValid());
    Tasks.Wait(ReadOnly);
    CHECK(Limited.load());
    Game.Shutdown();
    CHECK(Game.AddFeature<FProbe>(Trace, 30, false));
    CHECK(Game.AddFeature<FProbe>(Trace, 10));
    CHECK(Game.AddFeature<FProbe>(Trace, 20));
    CHECK(!Game.Initialize() && !Game.IsInitialized() && Factory->GetRegistryCount() == 0);
    CHECK(Trace.Valid && Trace.Used == 5);
    CHECK((Trace.Order == std::array<int, 8>{10, 20, 30, -20, -10}));

    Trace = {};
    CHECK(Game.AddFeature<FProbe>(Trace, 20) && Game.Initialize());
    CHECK(Game.AddFeature<FProbe>(Trace, 10));
    CHECK(Game.AttachExternalFeature(&Work));
    CHECK(!Game.AttachExternalFeature(&Work));
    Tasks.Advance(2);
    FGameplayFrameParams Params{};
    Params.Tasks = &Tasks;
    Params.bWaitTasksAtFrameEnd = false;
    for (std::uint64_t Frame = 1; Frame <= 256; ++Frame)
    {
        Params.FrameNumber = Frame;
        CHECK(Game.Tick(Params) == EGameplayTickResult::Pending);
        CHECK(Game.GetTickProgress().CompletedTick == Frame - 1);
        CHECK(Game.GetTickProgress().Tick == Frame);
    }
    Game.Shutdown();
    CHECK(Work.Drained && Work.Completed.load() == 256);
    CHECK(Trace.Valid && Trace.Used == 4 && (Trace.Order == std::array<int, 8>{20, 10, -10, -20}));
    CHECK(Factory->GetRegistryCount() == 0);
    return true;
}

struct FOrdered final : IGameplayFeature
{
    int Key = 0;
    int Order = 0;
    FGameplayPrerequisite Needs{};
    bool Attached = false;
    std::string_view GetName() const noexcept override { return "Ordered"; }
    const void* GetExclusiveKey() const noexcept override { return &Key; }
    std::int32_t GetOrder() const noexcept override { return Order; }
    std::span<const FGameplayPrerequisite> GetPrerequisites() const noexcept override
    {
        return {&Needs, Needs.Key ? 1u : 0u};
    }
    bool OnAttach(const FGameplayContext&) override { Attached = true; return true; }
    void OnDetach(const FGameplayContext&) noexcept override { Attached = false; }
};

bool ExerciseOrder()
{
    FOrdered A, B;
    FGame World;
    B.Order = 1;
    B.Needs = {A.GetExclusiveKey()};
    CHECK(World.AttachExternalFeature(&B) && World.ValidateOrder() == &B);
    CHECK(!World.Initialize() && !B.Attached);
    CHECK(World.AttachExternalFeature(&B) && World.AttachExternalFeature(&A));
    CHECK(!World.ValidateOrder() && World.Initialize() && A.Attached && B.Attached);
    CHECK(!World.DetachExternalFeature(&A) && A.Attached);
    CHECK(World.DetachExternalFeature(&B) && World.DetachExternalFeature(&A));
    CHECK(!World.AttachExternalFeature(&B) && !B.Attached && World.GetFeatureCount() == 0);
    B.Needs.Required = false;
    CHECK(World.AttachExternalFeature(&B));
    A.Order = 2;
    CHECK(!World.AttachExternalFeature(&A) && !A.Attached && World.GetFeatureCount() == 1);
    World.Shutdown();
    A.Needs = {B.GetExclusiveKey()};
    CHECK(World.AttachExternalFeature(&A) && World.AttachExternalFeature(&B));
    CHECK(World.ValidateOrder() == &B && !World.Initialize() && !A.Attached && !B.Attached);
    return true;
}

struct FFixedTraits : TGameplayTraits<ESpaceDimType::Space3D>
{
    static constexpr bool bUseFixedStep = true;
};
using FFixedGame = TGameplayFramework<TGameplayPolicyAdapter<ESpaceDimType::Space3D, FFixedTraits>>;

bool ExerciseTime()
{
    using EResult = EGameplayTickResult;
    FFixedGame A, B;
    CHECK(A.Initialize() && B.Initialize());
    constexpr double H = FFixedTraits::DefaultFixedDt;
    for (unsigned I = 0; I < 3; ++I)
    {
        CHECK(A.Tick({.FrameNumber = I, .DeltaTime = I == 0 ? 0.4 : 0.0}) == EResult::Success);
        CHECK(B.Tick({.FrameNumber = I, .DeltaTime = I == 1 ? 0.4 : 0.0}) == EResult::Success);
    }
    const auto& X = A.GetClock();
    const auto& Y = B.GetClock();
    CHECK(X.ElapsedTime == Y.ElapsedTime && X.FrameNumber == Y.FrameNumber && X.DeltaTime == Y.DeltaTime);
    CHECK(X.FixedStepCount == 8 && Y.FixedStepCount == 8);
    CHECK(X.CompletedFixedSteps == 24 && Y.CompletedFixedSteps == 16);
    CHECK(std::abs(X.PendingFixedTime) < 1e-12 && std::abs(Y.PendingFixedTime - 8 * H) < 1e-12);
    CHECK(B.Tick({.DeltaTime = 0}) == EResult::Success && Y.FixedTime() == X.FixedTime());
    CHECK(A.Tick({.DeltaTime = 0}) == EResult::Success && X.FixedStepCount == 0);
    CHECK(A.Tick({.DeltaTime = 0.25 * H}) == EResult::Success && !X.FixedStepCount);
    CHECK(A.Tick({.DeltaTime = 0.75 * H}) == EResult::Success && X.FixedStepCount == 1);
    for (int Seconds : {10, 15, 60})
    {
        const auto Before = X.CompletedFixedSteps;
        CHECK(A.Tick({.DeltaTime = static_cast<double>(Seconds)}) == EResult::Success);
        for (int I = 0; I < Seconds * 60 / 8 + 1; ++I)
        {
            CHECK(A.Tick({.DeltaTime = 0}) == EResult::Success);
        }
        CHECK(X.CompletedFixedSteps == Before + Seconds * 60 && std::abs(X.PendingFixedTime) < 1e-12);
    }

    // An exact integer reference in quarter steps, with bursts, repeated labels
    // and long sequences of fractional deltas. No scheduler or render dependency.
    std::uint64_t Quarters = 0, Done = 0;
    constexpr unsigned Count = 32768;
    std::uint32_t Seed = 7193;
    const auto Start = std::chrono::steady_clock::now();
    for (unsigned I = 0; I != Count; ++I)
    {
        Seed = Seed * 1664525u + 1013904223u;
        const unsigned Delta = (I % 257 == 0) ? 120 : Seed >> 28;
        Quarters += Delta;
        const auto Steps = std::min<std::uint64_t>(8, Quarters / 4);
        Quarters -= Steps * 4;
        Done += Steps;
        CHECK(B.Tick({.FrameNumber = 1, .DeltaTime = H * (Delta * 0.25)}) == EResult::Success);
        const auto* ECS = B.GetRegistry().GetSingleton<FSimulationClock>();
        CHECK(ECS && ECS->FixedStepCount == Steps && ECS->CompletedFixedSteps == Done + 24);
        CHECK(ECS->CompletedFixedSteps == Y.CompletedFixedSteps && ECS->PendingFixedTime == Y.PendingFixedTime);
        CHECK(std::abs(Y.PendingFixedTime - H * (0.25 * Quarters)) < 1e-10);
        CHECK(std::abs(Y.ElapsedTime - H * (Done + 24 + 0.25 * Quarters)) < 1e-12);
        CHECK(B.GetTickProgress().CompletedTick == I + 5);
    }
    const auto Elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - Start);
    std::printf("gameplay_clock ticks=%u steps=%llu us_per_tick=%.4f\n",
        Count, static_cast<unsigned long long>(Done), Elapsed.count() / Count);
    CHECK(B.Tick({.DeltaTime = std::numeric_limits<double>::max()}) == EResult::InvalidTime);
    CHECK(B.GetTickProgress().CompletedTick == Count + 4 && B.Tick({}) == EResult::InvalidTime);
    B.Shutdown();
    CHECK(B.Initialize() && !Y.CompletedFixedSteps && !Y.PendingFixedTime && !B.GetTickProgress().Tick);
    return true;
}

struct FCheckedWork final : IGameplayFeature
{
    bool Fixed = false;
    bool Throw = false;
    std::atomic<int> Calls{0};
    std::string_view GetName() const noexcept override { return "Checked"; }
    bool RequiresFixedStep() const noexcept override { return Fixed; }
    void Submit(const FGameplayTickContext& Context, bool Fail)
    {
        const auto Task = Context.Tasks->AddTask("World.Checked", [&](FTaskBuilder&)
        {
            return Context.CheckedTask([this, Fail]
            {
                ++Calls;
                if (Fail && Throw) { throw 17; }
                return !Fail;
            });
        });
        if (!Task.IsValid()) { Context.Fail(); }
    }
    void OnFixedTick(const FGameplayTickContext& Context) override
    {
        Submit(Context, Context.SubStepIndex == 1);
    }
    void OnTick(const FGameplayTickContext& Context) override
    {
        Submit(Context, Context.Clock->FrameNumber == 2);
    }
};

struct FFailingWriter final : IGameplayFeature
{
    std::string_view GetName() const noexcept override { return "FailingWriter"; }
    bool OnAttach(const FGameplayContext& Ctx) override { return Ctx.Registry->RegisterComponent<FValue>(); }
    void OnTick(const FGameplayTickContext& Ctx) override
    {
        auto* Token = Ctx.Registry->GetComponentLedgerToken<FValue>();
        if (!Token || !Ctx.Tasks->AddTask("World.Rejected", [&](FTaskBuilder& Builder)
        {
            (void)Builder.Write(*Token);
            return Ctx.CheckedTask([] { return false; });
        }).IsValid()) { Ctx.Fail(); }
    }
};

struct FDependent final : IGameplayFeature
{
    bool Published = false;
    std::string_view GetName() const noexcept override { return "Dependent"; }
    void OnTick(const FGameplayTickContext& Ctx) override
    {
        if (!Ctx.Synchronize<FValue>()) { Ctx.Fail(); return; }
        Published = true;
    }
};

bool ExerciseCompletion(FTaskSystem& Tasks)
{
    using EResult = EGameplayTickResult;
    {
        FGame Game;
        CHECK(Game.AddFeature<FFailingWriter>());
        const auto* Consumer = Game.AddFeature<FDependent>();
        CHECK(Consumer && Game.Initialize());
        Tasks.Advance(Tasks.Frame() + 1);
        CHECK(Game.Tick({.Tasks = &Tasks}) == EResult::TaskFailed);
        CHECK(Game.GetFailedFeatureName() == "FailingWriter" && !Consumer->Published);
        CHECK(Game.GetTickProgress().CompletedCallbacks == 1 && !Game.GetTickProgress().CompletedTick);
    }
    for (bool Fixed : {false, true})
    for (bool Throw : {false, true})
    {
        FCheckedWork Work;
        Work.Fixed = Fixed;
        Work.Throw = Throw;
        FGame Game;
        CHECK(Game.FinishTick() == EResult::NotInitialized);
        CHECK(Game.AttachExternalFeature(&Work) && Game.Initialize());
        Tasks.Advance(Tasks.Frame() + 1);
        FGameplayFrameParams Params{.FrameNumber = 1, .DeltaTime = 0, .Tasks = &Tasks, .bWaitTasksAtFrameEnd = false};
        CHECK(Game.Tick(Params) == EResult::Pending && !Game.GetTickProgress().CompletedTick);
        CHECK(Game.FinishTick() == EResult::Success && Game.FinishTick() == EResult::Success);
        CHECK(Work.Calls == 1 && Game.GetTickProgress().Phase == EGameplayPhase::Complete);
        Params.FrameNumber = 2;
        Params.DeltaTime = 0.125;
        const auto Result = Game.Tick(Params);
        CHECK(Result == (Fixed ? EResult::TaskFailed : EResult::Pending));
        CHECK((Throw ? Game.Tick(Params) : Game.FinishTick()) == EResult::TaskFailed);
        CHECK(Game.GetLastTickResult() == EResult::TaskFailed && Game.GetFailedFeatureName() == "Checked");
        CHECK(Work.Calls == (Fixed ? 3 : 2));
        const auto& P = Game.GetTickProgress();
        CHECK(P.Tick == 2 && P.CompletedTick == 1 && P.FrameNumber == 2 && P.CompletedCallbacks == 1);
        CHECK(P.Phase == (Fixed ? EGameplayPhase::FixedStep : EGameplayPhase::Update));
        CHECK(Game.GetClock().CompletedFixedSteps == (Fixed ? 1u : 0u));
        CHECK(Game.GetClock().FixedStepCount == (Fixed ? 1u : 0u));
        CHECK(Game.Tick({}) == EResult::TaskFailed && P.Tick == 2);
        Game.Shutdown();
        CHECK(Game.Initialize() && Game.Tick({}) == EResult::Success);
    }
    return true;
}

// No rendering, Archive, domain plugins or external effects. Replay an exact
// integer reference with a real task producer on both worker configurations.
struct FCounterWorld
{
    struct FDriver final : IGameplayFeature
    {
        std::uint64_t Value = 0;
        std::uint32_t Input = 0;
        std::string_view GetName() const noexcept override { return "Counter"; }
        bool SupportsReplay() const noexcept override { return true; }
        void OnTick(const FGameplayTickContext& Ctx) override
        {
            auto Work = [this]
            {
                if (Input == 777) { return false; }
                Value += Input;
                return true;
            };
            if (!Ctx.Tasks) { if (!Work()) { Ctx.Fail(); } return; }
            if (!Ctx.Tasks->AddTask("Counter", [&](FTaskBuilder&) { return Ctx.CheckedTask(Work); }).IsValid())
            {
                Ctx.Fail();
            }
        }
    } Driver;
    FFixedGame Game;
    bool Initialize(std::uint64_t Seed)
    {
        Driver.Value = Seed;
        if (!Seed && !Game.AddFeature<FDependent>()) { return false; }
        return Game.AttachExternalFeature(&Driver) && Game.Initialize();
    }
    bool Apply(std::uint32_t Input)
    {
        if (Input > 1000) { return false; }
        Driver.Input = Input;
        return true;
    }
    std::uint64_t Observe() const { return Driver.Value; }
};

bool ExerciseReplay(FTaskSystem& Tasks)
{
    using E = EGameplayReplayError;
    using FTape = TGameplayReplay<std::uint64_t, std::uint32_t, std::uint64_t>;
    struct FReentrantWorld : FCounterWorld
    {
        FTape* Recording = nullptr;
        bool Apply(std::uint32_t Input)
        {
            if (Recording)
            {
                std::unique_ptr<FReentrantWorld> Other;
                CHECK(Recording->Start(Other, 1, 1).Error == E::Discontinuity);
                CHECK(Recording->Record(*this, {}, 1).Error == E::Discontinuity);
                CHECK(Recording->Restore(Other, 1).Error == E::Discontinuity && !Other);
            }
            return FCounterWorld::Apply(Input);
        }
    };
    {
        FTape Nested;
        std::unique_ptr<FReentrantWorld> World;
        CHECK(Nested.Start(World, 1, 1));
        World->Recording = &Nested;
        CHECK(Nested.Record(*World, {}, 4) && Nested.Count == 1 && World->Observe() == 5);
        CHECK(Nested.Restore(World, 1) && World->Observe() == 5);
        CHECK(World->Game.Tick({.Tasks = &Tasks, .bWaitTasksAtFrameEnd = false}) == EGameplayTickResult::Pending);
        CHECK(Nested.Restore(World, 1).Error == E::Discontinuity);
        CHECK(World->Game.FinishTick() == EGameplayTickResult::Success);
    }
    constexpr std::size_t N = 65536;
    FTape Tape;
    std::unique_ptr<FCounterWorld> Live;
    CHECK(Tape.Start(Live, 0, 1).Error == E::UnsupportedFeature && !Live);
    CHECK(Tape.Start(Live, 3, 1));
    std::uint64_t Sum = 3;
    const auto Begin = std::chrono::steady_clock::now();
    for (std::uint32_t I = 0; I < N; ++I)
    {
        const auto In = I % 71;
        Sum += In;
        CHECK(Tape.Record(*Live, {.FrameNumber = I % 7, .DeltaTime = (I % 5) * (1.0 / 120)}, In, N));
        CHECK(Live->Observe() == Sum);
    }
    const auto Recorded = std::chrono::steady_clock::now();
    CHECK(Tape.Record(*Live, {}, 1, N).Error == E::Capacity && Live->Observe() == Sum);
    CHECK(Tape.Record(*Live, {.bWaitTasksAtFrameEnd = false}, 1).Error == E::Input);
    CHECK(Tape.Record(*Live, {}, 1001).Error == E::Input && Tape.Steps.size() == N);
    CHECK(Tape.Restore(Live, 1) && Live->Observe() == Sum);
    const auto Restored = std::chrono::steady_clock::now();
    const auto* Original = Live.get();
    Tape.Steps[31].Input = 777;
    const auto Failure = Tape.Restore(Live, 1, &Tasks);
    CHECK(Failure.Error == E::Simulation && Failure.Feature == "Counter" && Failure.Tick == 32
          && Failure.Simulation == EGameplayTickResult::TaskFailed && Live.get() == Original);
    Tape.Steps[31].Input = 31;
    // Compare a nontrivial prefix in the worker path. Do not alter the saved log.
    FTape Prefix = Tape;
    Prefix.Steps.resize(2048);
    Prefix.Count = Prefix.Steps.size();
    std::unique_ptr<FCounterWorld> Parallel;
    CHECK(Prefix.Restore(Parallel, 1, &Tasks));
    CHECK(Parallel->Observe() == Tape.Steps[2047].Expected && Live->Observe() == Sum);
    using Ms = std::chrono::duration<double, std::milli>;
    std::printf("replay ticks=%zu workers=%d parallel=%zu record_ms=%.3f restore_ms=%.3f step_bytes=%zu\n",
        N, MAHO_REPLAY_WORKERS, Prefix.Steps.size(), Ms(Recorded - Begin).count(),
        Ms(Restored - Recorded).count(), sizeof(FTape::FStep));
    return true;
}

struct FIsolationHost final : FEngineBase
{
    unsigned GetWorkerCount() const noexcept override { return MAHO_REPLAY_WORKERS; }
    int OnRun() override
    {
        return Exercise(TaskSystem()) && ExerciseOrder() && ExerciseTime() &&
            ExerciseCompletion(TaskSystem()) && ExerciseReplay(TaskSystem()) ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FIsolationHost)
