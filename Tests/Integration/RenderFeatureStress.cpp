// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <RenderFeature/RenderFeature.h>
#include <Runtime/EngineBase.h>
#include <SceneComponent/SceneComponents.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <type_traits>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
constexpr std::size_t KEntityCount = 32768;
constexpr std::size_t KHalf = KEntityCount / 2;
using FClock = std::chrono::steady_clock;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "RenderFeatureStress line %d: %s\n", __LINE__, #__VA_ARGS__); return false; \
} } while (false)

struct FExpected
{
    FEntity Entity;
    float Y = 0;
};

// Exclude producer edits, model verification and held-snapshot inspection from tick time.
// The world contains one feature, no asynchronous tasks, and precomputed world transforms.
struct FTimings
{
    std::vector<double> Microseconds;
    std::size_t Candidates = 0;
    std::size_t Submitted = 0;

    void Record(double Elapsed, const FRenderFeatureStats& Stats)
    {
        Microseconds.push_back(Elapsed);
        Candidates += Stats.LastVisitedEntities;
        Submitted += Stats.LastUpserts + Stats.LastRemovals;
    }

    void Print(int Dim, const char* Mode) const
    {
        auto Samples = Microseconds;
        std::sort(Samples.begin(), Samples.end());
        const auto N = Samples.size();
        const auto Median = (Samples[N / 2] + Samples[(N - 1) / 2]) / 2;
        std::printf("render dim=%d mode=%s proxies=%zu ticks=%zu median_us=%.2f p95_us=%.2f "
                    "avg_candidates=%.1f avg_submitted=%.1f\n",
            Dim, Mode, KEntityCount, N, Median, Samples[(95 * N + 99) / 100 - 1],
            static_cast<double>(Candidates) / N, static_cast<double>(Submitted) / N);
    }
};

template <bool Is2D>
bool Run()
{
    constexpr auto Dim = Is2D ? ESpaceDimType::Space2D : ESpaceDimType::Space3D;
    constexpr int Label = Is2D ? 2 : 3;
    constexpr auto Kind = Is2D ? ERenderProxyKind::Sprite : ERenderProxyKind::StaticMesh;
    using FWorld = TWorldTransformComponent<Dim>;
    using FComponent = std::conditional_t<Is2D, FSpriteComponent, FStaticMeshComponent>;
    TGameplayFramework<Dim> Game;
    auto* Render = Game.template AddFeature<TRenderFeature<Dim>>();
    CHECK(Render && Game.Initialize());
    auto& Reg = Game.GetRegistry();
    FGameplayFrameParams Step{};
    std::vector<FExpected> Model(KEntityCount);
    const auto Spawn = [&](std::size_t I)
    {
        FComponent Input{};
        if constexpr (Is2D) { Input.Proxy.Texture = {15, I + 1}; }
        else { Input.Proxy.Mesh = {7, I + 1}; }
        FWorld World{};
        World.RelativePosition.X = static_cast<float>(I);
        const auto Entity = Reg.CreateEntityInPartition(I < KHalf ? 1 : 2, World, Input,
            FRenderSortComponent{0, static_cast<std::int32_t>(I)});
        Model[I] = {Entity, 0};
        return Entity.IsValid();
    };
    const auto CheckModel = [&](const FRenderSceneSnapshot& Packet, std::size_t Expected)
    {
        CHECK(Packet && Packet->Size() == Expected && Packet->Dimension == Dim);
        std::vector<bool> Seen(Expected);
        for (std::size_t I = 0; I < Expected; ++I)
        {
            const auto& Proxy = (*Packet)[I];
            const auto Index = static_cast<std::size_t>(Proxy.OrderInLayer);
            CHECK(Index < Expected && !Seen[Index]);
            Seen[Index] = true;
            CHECK(Proxy.Key().Kind == Kind && Proxy.Object == Model[Index].Entity.Pack());
            CHECK(Proxy.RelativePosition.X == static_cast<float>(Index) && Proxy.RelativePosition.Y == Model[Index].Y);
            if constexpr (Is2D) { CHECK(std::get<FSpriteProxy>(Proxy.Payload).Texture.Low == Index + 1); }
            else { CHECK(std::get<FStaticMeshProxy>(Proxy.Payload).Mesh.Low == Index + 1); }
        }
        return true;
    };
    const auto Tick = [&](FTimings& Timings)
    {
        ++Step.FrameNumber;
        const auto Start = FClock::now();
        const auto Result = Game.Tick(Step);
        const double Us = std::chrono::duration<double, std::micro>(FClock::now() - Start).count();
        Timings.Record(Us, Render->GetStats());
        return Result == EGameplayTickResult::Success;
    };

    for (std::size_t I = 0; I < KEntityCount; ++I) { CHECK(Spawn(I)); }
    FTimings Setup, Idle, Sparse, Full, Churn;
    CHECK(Tick(Setup));
    const auto First = Render->Snapshot();
    CHECK(CheckModel(First, KEntityCount));
    std::printf("render dim=%d initial_us=%.2f pages=%zu\n", Label, Setup.Microseconds.front(), First->Pages.size());
    for (unsigned I = 0; I < 128; ++I)
    {
        CHECK(Tick(Idle) && Render->Snapshot() == First);
        CHECK(Render->GetStats().LastVisitedEntities == 0 && Render->GetStats().LastUpserts == 0
            && Render->GetStats().LastRemovals == 0);
    }
    Idle.Print(Label, "idle");

    std::size_t ChangedPages = 0;
    for (std::size_t I = 0; I < 64; ++I)
    {
        const auto Before = Render->Snapshot();
        auto& Target = Model[(I * 997) % KEntityCount];
        auto* World = Reg.template GetComponent<FWorld>(Target.Entity);
        CHECK(World);
        World->RelativePosition.Y = ++Target.Y;
        CHECK(Tick(Sparse));
        const auto Next = Render->Snapshot();
        CHECK(Next && Next->Revision > Before->Revision && Next->Pages.size() == Before->Pages.size());
        CHECK(Render->GetStats().LastVisitedEntities > 0 && Render->GetStats().LastVisitedEntities < KEntityCount);
        for (std::size_t J = 0; J < Next->Pages.size(); ++J)
        {
            ChangedPages += Next->Pages[J] != Before->Pages[J];
        }
    }
    CHECK(ChangedPages == Sparse.Microseconds.size());
    Sparse.Print(Label, "one_write");
    std::printf("render dim=%d one_write_avg_changed_pages=%.2f\n", Label,
        static_cast<double>(ChangedPages) / Sparse.Microseconds.size());
    const auto SparseResult = Render->Snapshot();
    CHECK(CheckModel(SparseResult, KEntityCount));
    // Writable access dirties the chunks even though the values are unchanged.
    Reg.Query().ForEach([](FWorld& World) { World.RelativePosition.Y += 0; });
    CHECK(Tick(Setup) && Render->Snapshot() == SparseResult);

    for (unsigned I = 0; I < 20; ++I)
    {
        Reg.Query().ForEach([](FWorld& World) { World.RelativePosition.Y += 1; });
        for (auto& Value : Model) { Value.Y += 1; }
        CHECK(Tick(Full) && Render->GetStats().LastVisitedEntities == KEntityCount);
    }
    Full.Print(Label, "all_write");
    CHECK(CheckModel(Render->Snapshot(), KEntityCount));
    for (unsigned I = 0; I < 4; ++I)
    {
        Reg.SetPartitionGroupActive(2, false);
        CHECK(Tick(Setup) && CheckModel(Render->Snapshot(), KHalf));
        Reg.SetPartitionGroupActive(2, true);
        CHECK(Tick(Setup) && CheckModel(Render->Snapshot(), KEntityCount));
        // Replace half the world at constant population. The old lifecycle events
        // overflow the ring. Surviving slots and fresh generations must still agree.
        CHECK(Reg.DestroyPartitionGroup(2) == KHalf);
        for (auto J = KHalf; J < KEntityCount; ++J)
        {
            const auto Previous = Model[J].Entity;
            CHECK(Spawn(J) && Model[J].Entity != Previous);
        }
        CHECK(Tick(Churn) && CheckModel(Render->Snapshot(), KEntityCount));
    }
    Churn.Print(Label, "replace_half");
    Reg.Clear();
    CHECK(Tick(Setup) && CheckModel(Render->Snapshot(), 0));
    Game.Shutdown();
    for (std::size_t I = 0; I < First->Size(); ++I)
    {
        CHECK((*First)[I].RelativePosition.Y == 0);
        CHECK((*SparseResult)[I].RelativePosition.Y <= 1);
    }
    return true;
}

class FRenderFeatureStressApp final : public FEngineBase
{
    int OnRun() override { return Run<true>() && Run<false>() ? 0 : 1; }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRenderFeatureStressApp)
