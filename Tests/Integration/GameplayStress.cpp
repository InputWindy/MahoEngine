// Copyright (c) 2026 Maho Engine contributors.
// Deterministic stress scenarios using only the public Gameplay services and the host's task system.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/Async/AsyncHost.h>
#include <Runtime/EngineBase.h>
#include <SceneFeature/SceneFeature.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FTime = std::chrono::steady_clock;
constexpr std::uint32_t KSeed = 0x62A41E37u;
constexpr std::uint32_t KCount = 32768;
constexpr std::uint32_t KRounds = 8;
constexpr std::uint32_t KQueries = 24;
constexpr std::uint32_t KGroups = 4;
constexpr std::uint32_t KCycles = 32;

#define CHECK(Expr) do { if (!(Expr)) { \
    std::fprintf(stderr, "Gameplay.Stress line=%d seed=%08x failed: %s\n", __LINE__, KSeed, #Expr); \
    return false; } } while (false)

double Millis(FTime::time_point Start)
{
    return std::chrono::duration<double, std::milli>(FTime::now() - Start).count();
}

template <bool Is2D>
constexpr auto KDim = Is2D ? ESpaceDimType::Space2D : ESpaceDimType::Space3D;

template <bool Is2D>
struct TStressTraits : TGameplayTraits<KDim<Is2D>>
{
    static constexpr bool bUseFixedStep = Is2D;
};

template <bool Is2D>
using TGame = TGameplayFramework<KDim<Is2D>, TStressTraits<Is2D>>;

template <bool Is2D>
auto* AddScene(TGame<Is2D>& Game, std::uint32_t Capacity = 256)
{
    FSceneFeatureDesc Desc{};
    Desc.bSpatialIndex = true;
    Desc.bWorldPartition = !Is2D;
    Desc.OriginPolicy = Is2D ? ELwcPolicyType::Disabled : ELwcPolicyType::TileRebase;
    Desc.LwcRebaseThreshold = 512;
    Desc.SpatialInitialCapacity = Capacity;
    return Game.template AddFeature<TSceneFeature<KDim<Is2D>>>(Desc);
}

struct FKey { std::uint32_t Id; };
struct FBounds { FAabb3 Box; std::uint64_t Layer; };
struct FRecord { FEntity Entity; FBounds Bounds; };

float Coord(std::mt19937& Rng)
{
    return static_cast<float>(Rng() % 1024) - 512.0f;
}

void Sync(TSpatialSyncBridge<FBounds>& Bridge)
{
    Bridge.SyncFromRegistry([](const FBounds& B) { return B.Box; },
        [](const IECSRegistry&, FEntity, const FBounds& B) { return B.Layer; });
}

// Independent inclusive box and sphere predicates. Inputs are small integers, exactly representable.
template <bool Is2D>
bool VerifyQueries(const ISpatialIndex& Index, const std::vector<FRecord>& Model, std::mt19937& Rng,
    double& QueryMs)
{
    std::vector<std::uint64_t> BoxIds, SphereIds, Actual;
    for (std::uint32_t Q = 0; Q < KQueries; ++Q)
    {
        const float R = Q == 0 ? 2048.0f : static_cast<float>(Rng() % 384);
        const FVec3 C{Coord(Rng), Coord(Rng), Is2D ? 700.0f : Coord(Rng)};
        const FAabb3 Box{{C.X - R, C.Y - R, Is2D ? 0.0f : C.Z - R},
                         {C.X + R, C.Y + R, Is2D ? 0.0f : C.Z + R}};
        const std::uint64_t High = Rng();
        const std::uint64_t Mask = Q == 0 ? KSpatialAllLayersMask :
            Q == 1 ? 0ull : Q == 2 ? (1ull << 63) : (High << 32) | Rng();
        BoxIds.clear();
        SphereIds.clear();
        for (const auto& Row : Model)
        {
            if ((Row.Bounds.Layer & Mask) == 0) { continue; }
            const auto& Min = Row.Bounds.Box.Min;
            const auto& Max = Row.Bounds.Box.Max;
            const float X = std::max({Min.X - C.X, C.X - Max.X, 0.0f});
            const float Y = std::max({Min.Y - C.Y, C.Y - Max.Y, 0.0f});
            const float Z = Is2D ? 0.0f : std::max({Min.Z - C.Z, C.Z - Max.Z, 0.0f});
            if (X <= R && Y <= R && Z <= R) { BoxIds.push_back(Row.Entity.Pack()); }
            if (X * X + Y * Y + Z * Z <= R * R) { SphereIds.push_back(Row.Entity.Pack()); }
        }
        std::sort(BoxIds.begin(), BoxIds.end());
        std::sort(SphereIds.begin(), SphereIds.end());
        auto Start = FTime::now();
        Index.QueryAabb(Box, Actual, Mask);
        QueryMs += Millis(Start);
        CHECK(Actual == BoxIds);
        Start = FTime::now();
        Index.QuerySphere(C, R, Actual, Mask);
        QueryMs += Millis(Start);
        CHECK(Actual == SphereIds);
    }
    return true;
}

template <bool Is2D>
bool StressRegistry(FTaskSystem& Tasks, std::uint64_t& Frame)
{
    const auto Start = FTime::now();
    TGame<Is2D> Game;
    FGameplayFrameworkDesc Desc{};
    auto* Scene = AddScene<Is2D>(Game, 1);
    CHECK(Scene);
    CHECK(Game.Initialize(Desc));
    auto& Reg = Game.GetRegistry();
    CHECK(Scene->GetSpatialIndex());
    auto& Index = *Scene->GetSpatialIndex();
    TSpatialSyncBridge<FBounds> Bridge;
    Bridge.Bind(Reg, Index);
    std::mt19937 Rng(KSeed);
    std::vector<FRecord> Model(KCount);
    auto Spawn = [&](std::uint32_t Id)
    {
        // One eighth starts concentrated at the same position, stressing ties in the index.
        const bool Dense = Id >= KCount * 7 / 8;
        const float X = Dense ? 0.0f : Coord(Rng);
        const float Y = Dense ? 0.0f : Coord(Rng);
        const float Z = Dense || Is2D ? 0.0f : Coord(Rng);
        const FBounds B{{{X, Y, Z}, {X + 2, Y + 2, Is2D ? 0.0f : Z + 2}}, 1ull << (Id % 64)};
        const auto Entity = Reg.CreateEntityInPartition(1 + Id % KGroups, FKey{Id}, B);
        Model[Id] = {Entity, B};
        return Entity.IsValid();
    };
    for (std::uint32_t I = 0; I < KCount; ++I) { CHECK(Spawn(I)); }
    Sync(Bridge);
    CHECK(Bridge.GetTrackedProxyCount() == KCount);
    const double InitMs = Millis(Start);
    const auto IdleStart = FTime::now();
    constexpr int KIdleTicks = 256;
    for (int I = 0; I != KIdleTicks; ++I)
    {
        CHECK(Reg.SetSingleton(FSimulationClock{static_cast<std::uint64_t>(I)}));
        Sync(Bridge);
        CHECK(Bridge.GetLastVisitedEntityCount() == 0 && Bridge.GetTrackedProxyCount() == KCount);
    }
    std::printf("idle dim=%d entities=%u ticks=%d us_per_sync=%.3f bounds_visited=0\n",
        Is2D ? 2 : 3, KCount, KIdleTicks, Millis(IdleStart) * 1000 / KIdleTicks);

    // Removing a tracked proxy and inserting a foreign one does not change the live count.
    CHECK(Index.Remove(Bridge.FindProxy(Model.front().Entity)));
    const auto Foreign = Index.Insert(Model.front().Bounds.Box, 0xCAFE);
    CHECK(Foreign.IsValid() && Index.GetStats().LiveCount == KCount);
    Sync(Bridge);
    CHECK(Index.IsValid(Foreign) && Index.IsValid(Bridge.FindProxy(Model.front().Entity)));
    CHECK(Index.GetStats().LiveCount == KCount + 1 && Index.Remove(Foreign));
    double TaskMs = 0, ChurnMs = 0, QueryMs = 0;
    std::uint32_t Overflows = 0;
    std::vector<std::pair<FEntity, FSpatialProxyHandle>> Retired;
    std::vector<FEcsLifecycleEvent> Removed;
    for (std::uint32_t Round = 0; Round < KRounds; ++Round)
    {
        Tasks.Advance(++Frame);
        Reg.BeginFrame(Frame);
        auto T = FTime::now();
        Reg.Query().ScheduleParallel(Tasks, "StressMove", [](const FKey& Key, FBounds& B)
        {
            B.Box.Min.X += (Key.Id & 1u) ? 3.0f : -1.0f;
        });
        Reg.Query().ScheduleParallel(Tasks, "StressResize", [](FBounds& B)
        {
            B.Box.Max.X = B.Box.Min.X + 2;
        });
        Tasks.Wait();
        TaskMs += Millis(T);
        for (std::uint32_t I = 0; I < KCount; ++I)
        {
            auto& Box = Model[I].Bounds.Box;
            const float Delta = (I & 1u) ? 3.0f : -1.0f;
            Box.Min.X += Delta;
            Box.Max.X += Delta;
        }
        T = FTime::now();
        Sync(Bridge);
        const auto Offset = Round % KGroups;
        const FChunkGroupId Group = 1 + Offset;
        Reg.SetPartitionGroupActive(Group, false);
        Sync(Bridge);
        CHECK(Bridge.GetTrackedProxyCount() == KCount - KCount / KGroups);
        Reg.SetPartitionGroupActive(Group, true);
        Sync(Bridge);
        CHECK(Bridge.GetTrackedProxyCount() == KCount);

        Retired.clear();
        for (auto I = Offset; I < KCount; I += KGroups)
        {
            const auto E = Model[I].Entity;
            const auto Proxy = Bridge.FindProxy(E);
            CHECK(Index.IsValid(Proxy));
            Retired.emplace_back(E, Proxy);
        }
        auto Cursor = Reg.GetLifecycleEventSequence();
        CHECK(Reg.DestroyPartitionGroup(Group) == KCount / KGroups);
        bool Overflow = false;
        (void)Reg.ReadComponentRemovals<FBounds>(Cursor, Removed, &Overflow);
        Overflows += Overflow ? 1u : 0u;
        for (auto I = Offset; I < KCount; I += KGroups) { CHECK(Spawn(I)); }
        Sync(Bridge); // Reused slots are already live before the bridge sees the tombstones.
        ChurnMs += Millis(T);
        CHECK(Reg.GetEntityCount() == KCount && Index.GetStats().LiveCount == KCount);
        for (const auto& [Entity, Proxy] : Retired)
        {
            CHECK(!Reg.IsAlive(Entity) && !Reg.DestroyEntity(Entity));
            CHECK(!Reg.GetComponentConst<FBounds>(Entity));
            CHECK(!Index.IsValid(Proxy) && !Index.Remove(Proxy));
        }
        for (std::uint32_t I = 0; I < KCount; ++I)
        {
            const auto& Row = Model[I];
            const auto* Key = Reg.GetComponentConst<FKey>(Row.Entity);
            const auto* B = Reg.GetComponentConst<FBounds>(Row.Entity);
            CHECK(Key && Key->Id == I && B && B->Layer == Row.Bounds.Layer);
            CHECK(B->Box.Min == Row.Bounds.Box.Min && B->Box.Max == Row.Bounds.Box.Max);
            FAabb3 Stored{};
            CHECK(Index.GetBounds(Bridge.FindProxy(Row.Entity), Stored));
            CHECK(Stored.Min == B->Box.Min && Stored.Max == B->Box.Max);
        }
        CHECK(VerifyQueries<Is2D>(Index, Model, Rng, QueryMs));
    }
    const auto Stats = Index.GetStats();
    // Removing just the bounds component exercises archetype changes independently of entity death.
    for (std::uint32_t I = 0; I < KCount; I += 2) { CHECK(Reg.RemoveComponent<FBounds>(Model[I].Entity)); }
    Sync(Bridge);
    CHECK(Index.GetStats().LiveCount == KCount / 2);
    for (std::uint32_t I = 0; I < KCount; I += 2) { CHECK(Reg.AddComponent(Model[I].Entity, Model[I].Bounds)); }
    Sync(Bridge);
    CHECK(Index.GetStats().LiveCount == KCount);
    const auto Old = Model.back().Entity;
    const auto Proxy = Bridge.FindProxy(Old);
    Reg.Clear();
    Sync(Bridge);
    CHECK(Index.GetStats().LiveCount == 0 && Reg.GetEntityCount() == 0);
    CHECK(Spawn(0));
    Sync(Bridge);
    CHECK(!Reg.IsAlive(Old) && !Index.IsValid(Proxy) && Index.GetStats().LiveCount == 1);
    const auto Other = Index.Insert({{-5, -5, -5}, {-4, -4, -4}}, 123);
    CHECK(Other.IsValid());
    Bridge.FullResync([](const FBounds& B) { return B.Box; });
    CHECK(Index.IsValid(Other) && Index.GetStats().LiveCount == 2);
    auto* Bounds = Reg.template GetComponent<FBounds>(Model[0].Entity);
    CHECK(Bounds);
    Bounds->Box = FAabb3::Empty();
    Sync(Bridge);
    CHECK(!Bridge.FindProxy(Model[0].Entity).IsValid() && Index.GetStats().LiveCount == 1);
    CHECK(Reg.AddComponent(Model[0].Entity, Model[0].Bounds));
    Sync(Bridge);
    CHECK(Index.IsValid(Other) && Index.GetStats().LiveCount == 2);
    Bridge.Bind(Reg, Index);
    CHECK(Index.IsValid(Other) && Index.GetStats().LiveCount == 1);
    Sync(Bridge);
    Index.Clear();
    Sync(Bridge);
    CHECK(Index.IsValid(Bridge.FindProxy(Model[0].Entity)) && Index.GetStats().LiveCount == 1);
    Bridge.Unbind();
    CHECK(Index.GetStats().LiveCount == 0);
    Game.Shutdown();
    std::printf("registry dim=%d live=%u rounds=%u retired=%u overflow=%u queries=%u depth=%u "
        "init_ms=%.2f tasks_ms=%.2f sync_churn_ms=%.2f query_ms=%.2f total_ms=%.2f\n",
        Is2D ? 2 : 3, KCount, KRounds, KRounds * (KCount / KGroups), Overflows, 2 * KQueries * KRounds,
        Stats.MaxDepth, InitMs, TaskMs, ChurnMs, QueryMs, Millis(Start));
    return true;
}

template <bool Is2D>
bool StressWorld()
{
    const auto Start = FTime::now();
    auto Ecs = GetService<IECSRegistryFactory>();
    auto Spatial = GetSpatialAccelService();
    auto Partition = GetWorldPartitionFactory();
    CHECK(Ecs && Spatial && Partition);
    const FServiceRegistry Empty;
    FGameplayFrameworkDesc Desc{};
    TGame<Is2D> Game;
    for (std::uint32_t Cycle = 0; Cycle < KCycles; ++Cycle)
    {
        FGameplayFrameParams Params{};
        CHECK(Game.Tick(Params) == EGameplayTickResult::NotInitialized);
        CHECK(!Game.Initialize(Desc, Empty));
        auto* Scene = AddScene<Is2D>(Game);
        CHECK(Scene && Game.Initialize(Desc) && !Game.Initialize(Desc));
        CHECK(Scene->GetSpatialIndex() && Game.GetClock().ElapsedTime == 0);
        CHECK(Ecs->GetRegistryCount() == 1 && Spatial->GetIndexCount() == 1);
        CHECK(Partition->GetSessionCount() == (Is2D ? 0u : 1u));
        CHECK(Scene->GetOriginTracker().GetState().Origin == FVec3d{});
        for (double Dt : {-1.0, std::numeric_limits<double>::quiet_NaN(),
                          std::numeric_limits<double>::infinity(), 0.5})
        {
            Params.DeltaTime = Dt;
            CHECK(Game.Tick(Params) == EGameplayTickResult::Success);
            const auto* Clock = std::as_const(Game.GetRegistry()).template GetSingleton<FSimulationClock>();
            CHECK(Clock && Clock->FrameNumber == Params.FrameNumber && Clock->DeltaTime == (Dt > 0 && std::isfinite(Dt) ? Dt : 0));
            CHECK(Clock->ElapsedTime == Clock->DeltaTime && Clock->ElapsedTime == Game.GetClock().ElapsedTime);
            CHECK(Clock->FixedStepCount == (Is2D && Dt == 0.5 ? 8u : 0u));
            ++Params.FrameNumber;
        }
        if constexpr (!Is2D)
        {
            auto& Index = *Scene->GetSpatialIndex();
            const auto H = Index.Insert({{3, 4, 5}, {7, 8, 9}}, 11);
            CHECK(Index.IsValid(H));
            constexpr int ShiftCount = 128;
            constexpr double ShiftDistance = 8192.0;
            const auto E = Scene->SpawnNode({KSeed, Cycle}, FTransform3D{{ShiftCount * ShiftDistance + 2, 0, 0}});
            CHECK(E.IsValid());
            CHECK(Game.Tick(Params) == EGameplayTickResult::Success);
            CHECK(Index.GetStats().LiveCount == 2);
            ++Params.FrameNumber;
            for (int I = 1; I <= ShiftCount; ++I)
            {
                Params.FocusWorldPos.X = I * ShiftDistance;
                CHECK(Scene->GetOriginTracker().Update(Params.FocusWorldPos));
            }
            CHECK(Game.Tick(Params) == EGameplayTickResult::Success);
            const auto* Origin = std::as_const(Game.GetRegistry()).template GetSingleton<FWorldOriginState>();
            CHECK(Origin && Origin->RebaseCount == ShiftCount && Origin->Origin == Params.FocusWorldPos);
            FAabb3 Shifted{};
            CHECK(Index.GetBounds(H, Shifted) && Shifted.Min.X == 3 - Params.FocusWorldPos.X);
            // Overflow of the origin history must preserve unrelated proxies and shift this one once.
            std::vector<std::uint64_t> Hits;
            Index.QueryAabb({{1, -1, -1}, {3, 1, 1}}, Hits);
            CHECK(Hits.size() == 1 && Hits[0] == E.Pack());
            const auto Snapshot = Game.GetClock();
            ++Params.FrameNumber;
            Params.FocusWorldPos.X = 1.0e40;
            CHECK(Game.Tick(Params) == EGameplayTickResult::OriginShiftFailed);
            CHECK(Game.GetFailedFeatureName() == "Scene");
            Params.FocusWorldPos = {};
            CHECK(Game.Tick(Params) == EGameplayTickResult::OriginShiftFailed);
            CHECK(Game.GetFailedFeatureName() == "Scene");
            CHECK(Game.GetClock().FrameNumber == Snapshot.FrameNumber);
            FAabb3 AfterFailure{};
            CHECK(Index.GetBounds(H, AfterFailure) && AfterFailure.Min == Shifted.Min && AfterFailure.Max == Shifted.Max);
        }
        Game.Shutdown();
        Game.Shutdown();
        CHECK(Game.Tick(Params) == EGameplayTickResult::NotInitialized);
        CHECK(Ecs->GetRegistryCount() == 0 && Spatial->GetIndexCount() == 0 && Partition->GetSessionCount() == 0);
    }
    CHECK(Game.Initialize(Desc) && Game.Tick({}) == EGameplayTickResult::Success);
    Game.Shutdown();
    std::printf("world dim=%d cycles=%u rebases=%u shift_failures=%u total_ms=%.2f\n",
        Is2D ? 2 : 3, KCycles, Is2D ? 0u : KCycles * 128, Is2D ? 0u : KCycles, Millis(Start));
    return true;
}

template <bool Is2D>
bool StressSnapshots(FTaskSystem& Tasks, std::uint64_t& Frame)
{
    const auto Start = FTime::now();
    constexpr std::uint32_t Nodes = 8192;
    constexpr double Anchor = Is2D ? 0 : 1048576;
    TGame<Is2D> Game;
    auto* Scene = AddScene<Is2D>(Game);
    CHECK(Scene);
    FGameplayFrameworkDesc Desc{};
    CHECK(Game.Initialize(Desc));
    auto& Reg = Game.GetRegistry();
    std::vector<FEntity> Candidates;
    for (std::uint32_t I = 0; I < Nodes; ++I)
    {
        const FEntityGuid Guid{KSeed, I};
        const auto X = Anchor + I;
        const auto Group = 1 + I % 2;
        FEntity E;
        if constexpr (Is2D)
        {
            E = Scene->SpawnNode(Guid, FTransform2D{{X, 0}}, {0.5f, 0.5f}, Group);
        }
        else
        {
            E = Scene->SpawnNode(Guid, FTransform3D{{X, 0, 0}}, {0.5f, 0.5f, 0.5f}, Group);
        }
        CHECK(E.IsValid());
        Candidates.push_back(E);
    }
    FGameplayFrameParams Params{};
    Params.FocusWorldPos.X = Anchor;
    Params.Tasks = &Tasks;
    const auto TickAndCount = [&](std::uint32_t Expected)
    {
        Params.FrameNumber = ++Frame;
        Tasks.Advance(Frame);
        return Game.Tick(Params) == EGameplayTickResult::Success && Scene->GetSpatialIndex()
            && Scene->GetSpatialIndex()->GetStats().LiveCount == Expected;
    };
    CHECK(TickAndCount(Nodes));
    const auto IdleStart = FTime::now();
    constexpr std::uint32_t Samples = 64;
    for (auto I = 0u; I < Samples; ++I)
    {
        CHECK(TickAndCount(Nodes) && Scene->GetStats().LastUpdatedNodeCount == 0);
    }
    const double IdleUs = Millis(IdleStart) * 1000 / Samples;
    const auto SparseStart = FTime::now();
    std::size_t Updated = 0;
    for (auto I = 0u; I < Samples; ++I)
    {
        const auto E = Candidates[Nodes / 2];
        auto* Local = Reg.template GetComponent<TLocalTransformComponent<KDim<Is2D>>>(E);
        CHECK(Local);
        Local->Value.Position.X += (I % 2 == 0 ? 1 : -1);
        CHECK(TickAndCount(Nodes));
        Updated += Scene->GetStats().LastUpdatedNodeCount;
        const auto* World = Reg.template GetComponentConst<TWorldTransformComponent<KDim<Is2D>>>(E);
        CHECK(World && World->Absolute.Position.X == Local->Value.Position.X);
    }
    std::printf("scene dim=%d entities=%u samples=%u idle_us=%.3f one_move_us=%.3f updated=%zu\n",
        Is2D ? 2 : 3, Nodes, Samples, IdleUs, Millis(SparseStart) * 1000 / Samples, Updated / Samples);
    CHECK(Updated > 0 && Updated < Nodes * Samples / 4);
    // A descendant in another partition and chunk must move even if its local column is clean.
    const auto SparseParent = Candidates.front();
    const auto SparseChild = Candidates.back();
    CHECK(Scene->SetParent(SparseChild, SparseParent) && TickAndCount(Nodes));
    const auto BeforeX = Reg.template GetComponentConst<TWorldTransformComponent<KDim<Is2D>>>(SparseChild)->Absolute.Position.X;
    auto* ParentLocal = Reg.template GetComponent<TLocalTransformComponent<KDim<Is2D>>>(SparseParent);
    CHECK(ParentLocal);
    ParentLocal->Value.Position.X += 3;
    CHECK(TickAndCount(Nodes) && Scene->GetStats().LastUpdatedNodeCount < Nodes / 4);
    CHECK(Reg.template GetComponentConst<TWorldTransformComponent<KDim<Is2D>>>(SparseChild)->Absolute.Position.X == BeforeX + 3);
    CHECK(Scene->SetParent(SparseChild, KInvalidEntity));
    Reg.template GetComponent<TLocalTransformComponent<KDim<Is2D>>>(SparseParent)->Value.Position.X -= 3;
    CHECK(TickAndCount(Nodes));
    const FAabb3 Region{{-1, -1, -1}, {float(Nodes), 1, 1}};
    std::vector<FSceneSnapshotItem> Snapshot, Filtered;
    Scene->ExtractSnapshotInBox(Region, Snapshot);
    CHECK(Snapshot.size() == Nodes);
    Reg.SetPartitionGroupActive(1, false);
    Scene->ExtractSnapshotForEntities(Candidates, Filtered);
    CHECK(Filtered.size() == Nodes / 2);
    for (const auto& Item : Filtered) { CHECK(Item.Guid.Low % 2 == 1); }
    CHECK(TickAndCount(Nodes / 2));
    Reg.SetPartitionGroupActive(1, true);
    CHECK(TickAndCount(Nodes));
    CHECK(Reg.DestroyPartitionGroup(1) == Nodes / 2);
    const auto PruneStart = FTime::now();
    const auto Pruned = Scene->ReconcileDeletedEntities();
    const double PruneMs = Millis(PruneStart);
    const auto Remaining = Scene->GetStats().TrackedGuidCount;
    CHECK(TickAndCount(Nodes / 2));
    Scene->ExtractSnapshotForEntities(Candidates, Filtered);
    CHECK(Filtered.size() == Nodes / 2);
    for (const auto& Item : Filtered) { CHECK(Item.Guid.Low % 2 == 1); }
    // Reuse a deleted GUID before reconciling. Compare the ordinary and wrapped ring paths.
    for (const auto Extra : {0u, 4096u})
    {
        const FEntityGuid Guid{KSeed + 1, Extra};
        const auto SpawnParent = [&]()
        {
            if constexpr (Is2D) { return Scene->SpawnNode(Guid, {}, {1, 1}, 3); }
            else { return Scene->SpawnNode(Guid, {}, {1, 1, 1}, 3); }
        };
        const auto Parent = SpawnParent();
        CHECK(Parent.IsValid() && Scene->SetParent(Candidates[1], Parent));
        CHECK(Scene->SetParent(Candidates[3], Candidates[1]));
        for (std::uint32_t I = 0; I < Extra; ++I) { CHECK(Reg.CreateEntityInPartition(3, FKey{I}).IsValid()); }
        CHECK(Reg.DestroyPartitionGroup(3) == Extra + 1);
        const auto Replacement = SpawnParent();
        CHECK(Replacement.IsValid() && Replacement != Parent && Scene->FindEntityByGuid(Guid) == Replacement);
        const auto ReconcileStart = FTime::now();
        (void)Scene->ReconcileDeletedEntities();
        const double ReconcileMs = Millis(ReconcileStart);
        const auto* Child = Reg.template GetComponentConst<FHierarchyComponent>(Candidates[1]);
        const auto* Grandchild = Reg.template GetComponentConst<FHierarchyComponent>(Candidates[3]);
        CHECK(Child && Grandchild);
        const bool Found = Scene->FindEntityByGuid(Guid) == Replacement;
        std::printf("scene_reuse dim=%d extra=%u guid=%d stale_parent=%d depth=%u grandchild_depth=%u reconcile_ms=%.3f\n",
            Is2D ? 2 : 3, Extra, int(Found), int(Child->Parent.IsValid()), Child->Depth, Grandchild->Depth, ReconcileMs);
        CHECK(Found && !Child->Parent.IsValid() && Child->Depth == 0 && Grandchild->Depth == 1);
        CHECK(Scene->DestroyNode(Replacement));
    }
    Game.Shutdown();
    CHECK(Game.GetFeatureCount() == 0);
    // Snapshots are values. No borrowed component, feature or registry is read after shutdown.
    for (std::size_t I = 0; I < Snapshot.size(); ++I)
    {
        const auto& Item = Snapshot[I];
        CHECK(I == 0 || Snapshot[I - 1].Entity < Item.Entity);
        CHECK(Item.Guid.High == KSeed && Item.Guid.Low < Nodes);
        CHECK(Item.Entity == Candidates[Item.Guid.Low] && Item.RelativePosition.X == float(Item.Guid.Low));
        CHECK(Item.RelativeWorldAabb.Min.X == Item.RelativePosition.X - 0.5f);
        CHECK(Item.RelativeWorldAabb.Max.X == Item.RelativePosition.X + 0.5f);
    }
    std::printf("scene dim=%d nodes=%u removed=%u reconciled=%zu tracked_guids=%zu visible=%zu prune_ms=%.3f total_ms=%.2f\n",
        Is2D ? 2 : 3, Nodes, Nodes / 2, Pruned, std::size_t(Remaining), Filtered.size(), PruneMs, Millis(Start));
    CHECK(Remaining == Nodes / 2);
    return true;
}

// Isolate boundary failures from the throughput run. Fresh worlds start with a zero lifecycle cursor.
template <bool Is2D>
bool RemovalBursts(std::uint32_t Count)
{
    TGame<Is2D> Game;
    auto* Scene = AddScene<Is2D>(Game);
    CHECK(Scene && Game.Initialize());
    auto& Reg = Game.GetRegistry();
    CHECK(Scene->GetSpatialIndex());
    auto& Index = *Scene->GetSpatialIndex();
    TSpatialSyncBridge<FBounds> Bridge;
    Bridge.Bind(Reg, Index);
    std::vector<FEntity> Entities;
    for (std::uint32_t I = 0; I < Count; ++I)
    {
        const auto E = Reg.CreateEntity(FKey{I}, FBounds{{{0, 0, 0}, {1, 1, 0}}, 1});
        CHECK(E.IsValid());
        Entities.push_back(E);
    }
    Sync(Bridge);
    CHECK(Index.GetStats().LiveCount == Count);
    auto Cursor = Reg.GetLifecycleEventSequence();
    CHECK(Cursor == 0);
    std::vector<FEcsLifecycleEvent> Events;
    for (std::uint32_t Pass = 1; Pass <= 2; ++Pass)
    {
        for (const FEntity E : Entities) { CHECK(Reg.RemoveComponent<FBounds>(E) && Reg.IsAlive(E)); }
        const auto T = FTime::now();
        bool Overflow = false;
        const auto Read = Reg.ReadComponentRemovals<FBounds>(Cursor, Events, &Overflow);
        CHECK(Cursor == Reg.GetLifecycleEventSequence());
        Sync(Bridge);
        const double SyncMs = Millis(T);
        std::vector<std::uint64_t> Hits;
        Index.QueryAabb({{0, 0, 0}, {1, 1, 0}}, Hits);
        const auto Stale = Hits.size();
        const auto Tracked = Bridge.GetTrackedProxyCount();
        Bridge.FullResync([](const FBounds& B) { return B.Box; });
        std::printf("removal dim=%d pass=%u erased=%u events=%zu overflow=%d tracked=%zu stale_hits=%zu after_resync=%u read_sync_ms=%.3f\n",
            Is2D ? 2 : 3, Pass, Count, Read, int(Overflow), Tracked, Stale, Index.GetStats().LiveCount, SyncMs);
        CHECK(Index.GetStats().LiveCount == 0);
        CHECK(Tracked == 0 && Stale == 0 && Overflow == (Read < Count));
        CHECK(Reg.ReadComponentRemovals<FBounds>(Cursor, Events, &Overflow) == 0 && !Overflow);
        if (Pass == 1)
        {
            for (const FEntity E : Entities) { CHECK(Reg.AddComponent(E, FBounds{{{0, 0, 0}, {1, 1, 0}}, 1})); }
            Sync(Bridge);
            CHECK(Index.GetStats().LiveCount == Count);
        }
    }
    Bridge.Unbind();
    return true;
}

template <bool Is2D>
bool ExtremeRadius()
{
    TGame<Is2D> Game;
    auto* Scene = AddScene<Is2D>(Game);
    CHECK(Scene && Game.Initialize() && Scene->GetSpatialIndex());
    auto& Index = *Scene->GetSpatialIndex();
    CHECK(Index.IsValid(Index.Insert({{-1, -1, 0}, {1, 1, 0}}, 42)));
    CHECK(Index.IsValid(Index.Insert({{3e19f, 0, 0}, {4e19f, 1, 0}}, 99)));
    std::vector<std::uint64_t> Hits;
    for (const auto R : {1.0e19f, 2.0e19f})
    {
        Index.QuerySphere({}, R, Hits);
        CHECK(Hits.size() == 1 && Hits.front() == 42);
    }
    Index.QuerySphere({}, 3.0e19f, Hits);
    CHECK(Hits.size() == 2 && Hits[0] == 42 && Hits[1] == 99);
    Index.Clear();
    CHECK(Index.IsValid(Index.Insert({{1.0e-24f, 0, 0}, {2.0e-24f, 1, 0}}, 11)));
    for (const auto R : {-1.0f, 0.0f, 1.0e-25f, std::numeric_limits<float>::infinity(),
                         std::numeric_limits<float>::quiet_NaN()})
    {
        Index.QuerySphere({}, R, Hits);
        CHECK(Hits.empty());
    }
    Index.QuerySphere({}, 1.0e-24f, Hits);
    CHECK(Hits.size() == 1 && Hits.front() == 11);
    const auto Proxy = Index.Insert({{1, 1, 0}, {2, 2, 1}}, 999);
    CHECK(Proxy.IsValid());
    const FAabb3 TooFar{{1.25e38f, 1, 0}, {1.25e38f, 2, 1}};
    CHECK(Index.Update(Proxy, TooFar) == ESpatialUpdateResult::InvalidHandleOrBounds);
    FAabb3 Original{};
    CHECK(Index.GetBounds(Proxy, Original) && Original.Min.X == 1 && Original.Max.X == 2);
    Index.QueryAabb(Original, Hits);
    CHECK(Hits.size() == 1 && Hits[0] == 999);
    std::printf("radius dim=%d finite_large=ok finite_small=ok tangent=ok invalid=ok\n", Is2D ? 2 : 3);
    return true;
}

struct FGameplayStress final : FEngineBase
{
    bool Boundaries = false;
    bool OnParseCommandLine(int Argc, const char* const* Argv) override
    {
        for (int I = 1; I < Argc; ++I)
        {
            if (std::string_view(Argv[I]) == "--boundaries") { Boundaries = true; }
        }
        return true;
    }

    int OnRun() override
    {
        std::printf("Gameplay.Stress seed=%08x mode=%s\n", KSeed, Boundaries ? "boundaries" : "stress");
        std::uint64_t Frame = 0;
        bool Ok = true;
        if (Boundaries)
        {
            for (const auto Count : {4096u, 4097u, 32768u})
            {
                Ok &= RemovalBursts<true>(Count);
                Ok &= RemovalBursts<false>(Count);
            }
            Ok &= ExtremeRadius<true>();
            Ok &= ExtremeRadius<false>();
        }
        else
        {
            Ok &= StressRegistry<true>(TaskSystem(), Frame);
            Ok &= StressRegistry<false>(TaskSystem(), Frame);
            Ok &= StressWorld<true>();
            Ok &= StressWorld<false>();
            Ok &= StressSnapshots<true>(TaskSystem(), Frame);
            Ok &= StressSnapshots<false>(TaskSystem(), Frame);
        }
        return Ok ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FGameplayStress)
