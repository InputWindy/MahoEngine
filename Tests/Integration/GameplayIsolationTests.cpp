// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include "GameplayStorageCases.h"
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/EngineBase.h>
#include <array>
#include <atomic>
#include <cstdio>

#if __has_include(<SceneComponent/SceneComponents.h>) || __has_include(<SceneFeature/SceneFeature.h>) || __has_include(<Physics/IPhysics.h>)
#error The bare gameplay framework must not pull in domain contracts
#endif

namespace
{
using namespace Maho;
using FGame = TGameplayFramework<ESpaceDimType::Space3D>;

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
        CHECK(Game.Tick(Params) == EGameplayTickResult::Success);
    }
    Game.Shutdown();
    CHECK(Work.Drained && Work.Completed.load() == 256);
    CHECK(Trace.Valid && Trace.Used == 4 && (Trace.Order == std::array<int, 8>{20, 10, -10, -20}));
    CHECK(Factory->GetRegistryCount() == 0);
    return true;
}

struct FIsolationHost final : FEngineBase
{
    int OnRun() override { return Exercise(TaskSystem()) ? 0 : 1; }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FIsolationHost)
