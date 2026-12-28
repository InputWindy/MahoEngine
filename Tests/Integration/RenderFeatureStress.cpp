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
    FRenderIntent Intent{};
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
        Input.Intent.Flags = static_cast<std::uint32_t>(I) & FRenderIntent::AllFlags;
        if constexpr (Is2D) { Input.Proxy.Texture = {15, I + 1}; }
        else { Input.Mesh = {7, I + 1}; }
        FWorld World{};
        World.RelativePosition.X = static_cast<float>(I);
        const auto Entity = Reg.CreateEntityInPartition(I < KHalf ? 1 : 2, World, Input,
            FRenderSortComponent{0, static_cast<std::int32_t>(I)});
        Model[I] = {Entity, 0, Input.Intent};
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
            CHECK(Proxy.Intent == Model[Index].Intent);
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

    FTimings IntentEdits;
    std::size_t IntentRows = 0;
    for (std::size_t I = 0; I < 64; ++I)
    {
        const auto Before = Render->Snapshot();
        const auto Index = (I * 997) % KEntityCount;
        const auto& Previous = (*Before)[Index];
        auto& Target = Model[static_cast<std::size_t>(Previous.OrderInLayer)];
        auto* Component = Reg.template GetComponent<FComponent>(Target.Entity);
        CHECK(Component && Component->Intent == Previous.Intent);
        const auto Bit = ERenderParticipation::Capture;
        Target.Intent.Set(Bit, !Previous.Intent.Allows(Bit));
        Component->Intent = Target.Intent;
        CHECK(Tick(IntentEdits));
        const auto Next = Render->Snapshot();
        CHECK(Next && Next->Revision > Before->Revision && Next->Pages.size() == Before->Pages.size());
        CHECK(Next->Size() == KEntityCount && (*Next)[Index].Intent == Target.Intent && Previous.Intent != Target.Intent);
        const auto Changes = Next->ChangesSince(Before);
        CHECK(Changes && Changes->size() == 1);
        const auto& Edit = Changes->front();
        CHECK(Edit.Key == Previous.Key() && Edit.Before == Index && Edit.After == Index);
        IntentRows += Changes->size();
        CHECK(Render->GetStats().LastVisitedEntities > 0 && Render->GetStats().LastVisitedEntities < KEntityCount);
        for (std::size_t J = 0; J < Next->Pages.size(); ++J)
        {
            CHECK((Next->Pages[J] != Before->Pages[J]) == (J == Index / FRenderProxyPage::Capacity));
        }
    }
    IntentEdits.Print(Label, "one_intent");
    std::printf("render dim=%d mode=intent_delta edits=%zu rows=%zu bytes=%zu\n", Label,
        IntentEdits.Microseconds.size(), IntentRows, IntentRows * sizeof(FRenderProxyChange));
    CHECK(CheckModel(Render->Snapshot(), KEntityCount));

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
        const auto Changes = Next->ChangesSince(Before);
        CHECK(Changes && Changes->size() == 1);
        const auto& Edit = Changes->front();
        CHECK(Edit.Before == Edit.After && Edit.After < Next->Size() && Edit.Key.Object == Target.Entity.Pack());
        CHECK((*Before)[Edit.Before].RelativePosition.Y + 1 == (*Next)[Edit.After].RelativePosition.Y);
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
        const auto Before = Render->Snapshot();
        Reg.Query().ForEach([](FWorld& World) { World.RelativePosition.Y += 1; });
        for (auto& Value : Model) { Value.Y += 1; }
        CHECK(Tick(Full) && Render->GetStats().LastVisitedEntities == KEntityCount);
        const auto Changes = Render->Snapshot()->ChangesSince(Before);
        CHECK(Changes && Changes->size() == KEntityCount);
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
        const auto Before = Render->Snapshot();
        for (auto J = KHalf; J < KEntityCount; ++J)
        {
            const auto Previous = Model[J].Entity;
            CHECK(Spawn(J) && Model[J].Entity != Previous);
        }
        CHECK(Tick(Churn) && CheckModel(Render->Snapshot(), KEntityCount));
        const auto Next = Render->Snapshot();
        const auto Changes = Next->ChangesSince(Before);
        CHECK(Changes);
        std::size_t Added = 0, Removed = 0;
        for (const auto& Edit : *Changes)
        {
            Added += Edit.IsAddition();
            Removed += Edit.IsRemoval();
            CHECK(Edit.IsAddition() || (*Before)[Edit.Before].Key() == Edit.Key);
            CHECK(Edit.IsRemoval() || (*Next)[Edit.After].Key() == Edit.Key);
        }
        CHECK(Added == KHalf && Removed == KHalf);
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

// Each object initially uses the same 64 slots. A single edit must detach
// just that object's table and the page holding its proxy. Timings for writes
// include the public setters, separately from the cost of the following Tick.
bool MaterialChanges()
{
    constexpr auto Dim = ESpaceDimType::Space3D;
    constexpr std::uint32_t Slots = 64;
    constexpr std::uint32_t Last = KMaxMeshMaterialSlots - 1;
    constexpr FAssetGuid Mesh{14, 1};
    TGameplayFramework<Dim> Game;
    auto* Render = Game.AddFeature<TRenderFeature<Dim>>();
    CHECK(Render && Game.Initialize());
    auto& Reg = Game.GetRegistry();
    FStaticMeshComponent Component{};
    Component.Mesh = Mesh;
    FMeshMaterialOverrides Base;
    for (std::uint32_t Slot = 0; Slot < Slots - 1; ++Slot)
    {
        CHECK(Base.SetMaterial(Slot, {11, Slot + 1}));
    }
    CHECK(Base.SetMaterial(Last, {11, Slots}));
    std::vector<FEntity> Objects;
    Objects.reserve(KEntityCount);
    for (std::size_t I = 0; I < KEntityCount; ++I)
    {
        auto Entity = Reg.CreateEntityInPartition(I < KHalf ? 1 : 2, FWorldTransform3DComponent{}, Component);
        CHECK(Entity.IsValid() && Render->SetMaterials<FStaticMeshComponent>(Entity, Base));
        Objects.push_back(Entity);
    }
    FGameplayFrameParams Step{};
    const auto Tick = [&](FTimings& Sync, FTimings* Total = nullptr, FClock::time_point Start = {})
    {
        ++Step.FrameNumber;
        const auto Begin = FClock::now();
        const auto Result = Game.Tick(Step);
        const auto End = FClock::now();
        Sync.Record(std::chrono::duration<double, std::micro>(End - Begin).count(), Render->GetStats());
        if (Total) { Total->Record(std::chrono::duration<double, std::micro>(End - Start).count(), Render->GetStats()); }
        return Result == EGameplayTickResult::Success;
    };
    FTimings Setup, Idle, Single, SingleTotal, Batch, BatchTotal;
    CHECK(Tick(Setup));
    const auto First = Render->Snapshot();
    CHECK(First && First->Size() == KEntityCount);
    const auto At = [](const FRenderSceneSnapshot& S, std::size_t Index) -> const FMeshMaterialOverrides&
    {
        return std::get<FStaticMeshProxy>((*S)[Index].Payload).OverrideMaterials;
    };
    for (unsigned I = 0; I < 128; ++I)
    {
        CHECK(Tick(Idle) && Render->Snapshot() == First && !Render->GetStats().LastVisitedEntities);
    }
    Idle.Print(3, "slots_idle");
    for (std::size_t I = 0; I < 64; ++I)
    {
        const auto Before = Render->Snapshot();
        const auto Index = (I * 997) % KEntityCount;
        const auto Entity = FEntity::Unpack((*Before)[Index].Object);
        const FAssetGuid Replacement{12, I + 1};
        const auto Start = FClock::now();
        CHECK(Render->SetMaterial<FStaticMeshComponent>(Entity, Last, Replacement));
        CHECK(Tick(Single, &SingleTotal, Start));
        const auto Next = Render->Snapshot();
        CHECK(Next && Next->Size() == KEntityCount && Next->Pages.size() == Before->Pages.size());
        const auto Changes = Next->ChangesSince(Before);
        CHECK(Changes && Changes->size() == 1);
        CHECK(Changes->front().Before == Index && Changes->front().After == Index);
        for (std::size_t P = 0; P < Before->Pages.size(); ++P)
        {
            CHECK((Next->Pages[P] != Before->Pages[P]) == (P == Index / FRenderProxyPage::Capacity));
        }
        CHECK(At(Next, Index).Size() == Slots && At(Next, Index).GetMaterial(Last) == Replacement
            && At(Before, Index).GetMaterial(Last) == FAssetGuid{11, Slots});
    }
    Single.Print(3, "slot_single_sync");
    SingleTotal.Print(3, "slot_single_total");
    const auto Partial = Render->Snapshot();
    for (unsigned I = 0; I < 10; ++I)
    {
        auto Set = Base;
        const FAssetGuid Replacement{13, I + 1};
        CHECK(Set.SetMaterial(Last, Replacement));
        const auto Start = FClock::now();
        for (const auto Entity : Objects) { CHECK(Render->SetMaterials<FStaticMeshComponent>(Entity, Set)); }
        CHECK(Tick(Batch, &BatchTotal, Start));
        const auto Next = Render->Snapshot();
        CHECK(Next && Next->Size() == KEntityCount && Render->GetStats().LastVisitedEntities == KEntityCount);
        for (std::size_t J = 0; J < KEntityCount; ++J)
        {
            CHECK(At(Next, J).Size() == Slots && At(Next, J).GetMaterial(Last) == Replacement
                && At(Next, J).GetMaterial(0) == FAssetGuid{11, 1});
        }
    }
    Batch.Print(3, "slots_batch_sync");
    BatchTotal.Print(3, "slots_batch_total");
    // Force tombstone overflow with a full half-world replacement. The new
    // instances have the same mesh and must start with no overrides.
    CHECK(Reg.DestroyPartitionGroup(2) == KHalf);
    for (std::size_t I = 0; I < KHalf; ++I)
    {
        CHECK(Reg.CreateEntityInPartition(2, FWorldTransform3DComponent{}, Component).IsValid());
    }
    CHECK(Tick(Setup));
    const auto New = Render->Snapshot();
    CHECK(New && New->Size() == KEntityCount);
    std::size_t Retained = 0;
    for (std::size_t J = 0; J < KEntityCount; ++J)
    {
        const auto Group = Reg.GetEntityPartitionGroup(FEntity::Unpack((*New)[J].Object));
        CHECK(Group == 1 || Group == 2);
        if (Group == 1)
        {
            CHECK(At(New, J).GetMaterial(Last) == FAssetGuid{13, 10});
            ++Retained;
        }
        else { CHECK(At(New, J).Size() == 0); }
    }
    CHECK(Retained == KHalf);
    Game.Shutdown();
    for (std::size_t J = 0; J < KEntityCount; ++J)
    {
        CHECK(At(First, J).GetMaterial(Last) == FAssetGuid{11, Slots});
    }
    CHECK(At(Partial, 0).GetMaterial(Last) == FAssetGuid{12, 1});
    return true;
}

class FRenderFeatureStressApp final : public FEngineBase
{
    int OnRun() override { return Run<true>() && Run<false>() && MaterialChanges() ? 0 : 1; }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRenderFeatureStressApp)
