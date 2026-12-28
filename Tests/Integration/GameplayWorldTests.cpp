// Copyright (c) 2026 Maho Engine contributors.
// Comprehensive contract, fault-injection, concurrency, lifecycle, and E2E test suite for
// Gameplay / World v2 parallel mechanisms:
//   1. ECS v2: FMemory 16KB chunks, ChunkGroup O(Chunk) ops, Singletons, Lifecycle Tombstone streams,
//      thread-safe external-slot ECB, parallel const queries + LedgerToken RAW/WAW/WAR, 2k+ entity stress.
//   2. Gameplay scene feature: dimensional attachment, reparenting, cycle rejection, detach and rollback,
//      DestroySubtree vs DetachChildren, rotated/scaled OBB->AABB, same-tick task writes and spatial sync.
//   3. SpatialAccel v2: Generational handle ABA protection, 2D/3D BVH balance at 500+ nodes, QuerySphere,
//      QueryFrustum, QueryRay (negative TMin, NaN, zero-dir), QueryRayAll, QuerySelfPairs, LayerMask,
//      double-precision ShiftOrigin.
//   4. WorldPartition v2: Hash-bucketed SpatialHash (oversized cells, zero phantom keys in QueryCellsAt),
//      HLOD out-of-range unload (no zombie resurrection!), partial-sibling rollback (no ghosting!),
//      multi-source bActivate OR arbitration, SectorCoversCell (<360 vs 180 deg), Box per-axis XY_Floor
//      hysteresis, LoadGeneration + NotifyCellLoadFailed recovery, DataLayer fail-closed, LevelInstancePacker
//      exact bounds + distinct counts.
//   5. SpatialLease v2: Per-world isolation, atomic TryCommitWrite CAS under multithread contention,
//      half-open boundary faces (no mutual lockout), ActorId auth, TTL expiry & stop-period admission closing.
//   6. TGameplayFramework<Space3D> full E2E: 200 km LWC + async streaming + fault injection
//      (failing/throwing cell loader) + CellScoped delta persistence + GlobalRoaming promotion + Frustum extract.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/Async/AsyncHost.h>
#include <Runtime/EngineBase.h>
#include <SceneFeature/SceneFeature.h>
#include <WorldPartition/LevelInstancePacker.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

#define CHECK(Expr)                                                                               \
    do                                                                                            \
    {                                                                                             \
        if (!(Expr))                                                                              \
        {                                                                                         \
            std::fprintf(stderr, "GameplayWorldTests FAILED at line %d: %s\n", __LINE__, #Expr);  \
            return false;                                                                         \
        }                                                                                         \
    } while (false)

bool Near(float A, float B, float Eps = 1e-3f) noexcept { return std::abs(A - B) <= Eps; }
bool NearD(double A, double B, double Eps = 1e-6) noexcept { return std::abs(A - B) <= Eps; }

struct FPositionComp { float X = 0.0f; float Y = 0.0f; float Z = 0.0f; };
struct FVelocityComp { float Vx = 0.0f; float Vy = 0.0f; float Vz = 0.0f; };
struct FEnemyTag {};
struct alignas(32) FAligned32Comp { float Data[8]{}; };

// ── 1. ECS v2 Contract, Singletons, Tombstones, Safe ECB, Parallel & Scale ──────────────────────

bool TestEcsV2(Maho::FTaskSystem& Tasks, const Maho::FWorkerPool& Pool)
{
    using namespace Maho;
    auto EcsSvc = GetService<IECSRegistryFactory>();
    CHECK(EcsSvc);
    IECSRegistry* Reg = EcsSvc->CreateRegistry("EcsV2Test");
    CHECK(Reg != nullptr);

    // Registering task access before a type exists must not reserve a fake layout.
    const auto Token = Reg->GetComponentLedgerToken<FPositionComp>();
    CHECK(Token && !Reg->IsComponentRegistered<FPositionComp>());
    struct alignas(64) FAlignedState { std::uint64_t Value = 0; std::uint64_t Padding[7]{}; };
    CHECK(Reg->SetSingleton(FAlignedState{91}));
    auto* Aligned = Reg->GetSingleton<FAlignedState>();
    CHECK(Aligned && reinterpret_cast<std::uintptr_t>(Aligned) % alignof(FAlignedState) == 0);
    CHECK(Reg->SetSingleton(*Aligned) && Aligned->Value == 91);
    CHECK(Reg->RemoveSingleton<FAlignedState>());

    // Singletons
    CHECK(!Reg->HasSingleton<FSimulationClock>());
    FSimulationClock Clk{};
    Clk.FrameNumber = 7;
    Clk.DeltaTime   = 0.016;
    CHECK(Reg->SetSingleton(Clk));
    CHECK(Reg->HasSingleton<FSimulationClock>());
    CHECK(Reg->GetSingleton<FSimulationClock>()->FrameNumber == 7u);
    CHECK(Reg->RemoveSingleton<FSimulationClock>());
    CHECK(!Reg->HasSingleton<FSimulationClock>());

    // Component name ownership (temporary string_view must not dangle!)
    {
        std::string TempName = "TransientNameComp";
        FComponentTypeDesc Desc = MakeComponentDesc<FPositionComp>();
        Desc.Name = TempName;
        CHECK(Reg->RegisterComponentRaw(Desc));
        TempName = "XXXXXXXXXXXXXXXXX";
    }
    CHECK(Reg->IsComponentRegistered<FPositionComp>());
    CHECK(Reg->GetComponentLedgerToken<FPositionComp>() == Token);
    CHECK(Reg->GetComponentNameRaw(TypeToken<FPositionComp>()) == "TransientNameComp");

    // 2,500 entities across chunks (tests O(1) NonFullChunksByGroup + FMemory 16KB allocation)
    std::uint64_t Cursor = Reg->GetLifecycleEventSequence();
    std::vector<FEntity> Entities;
    Entities.reserve(2500);
    for (int I = 0; I < 2500; ++I)
    {
        const FChunkGroupId Grp = (I < 2000) ? FChunkGroupId{ 10 } : FChunkGroupId{ 20 };
        const FEntity E = Reg->CreateEntityInPartition(Grp,
            FPositionComp{ static_cast<float>(I), 0.0f, 0.0f },
            FVelocityComp{ 1.0f, 2.0f, 3.0f });
        CHECK(E.IsValid());
        Entities.push_back(E);
    }
    CHECK(Reg->GetEntityCount() == 2500u);
    CHECK(Reg->GetChunkCount() >= 2u);
    CHECK(Reg->GetPartitionGroupEntityCount(10) == 2000u);

    // Parallel const-callable query + ECB from worker & external threads (including 32-byte aligned component)
    Tasks.Advance(1);
    FEntityCommandBuffer Ecb(Pool);
    Reg->Query().ScheduleParallel(Tasks, "IntegratePos",
        [&Pool, &Ecb](FEntity E, FPositionComp& P, const FVelocityComp& V)
        {
            P.X += V.Vx;
            P.Y += V.Vy;
            if (E.Index % 500 == 0)
            {
                auto Writer = Ecb.AsParallelWriter(Pool);
                Writer.AddComponent(E, FAligned32Comp{ { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f } });
            }
        });
    // Concurrently push from two external (non-worker) threads to prove ExternalMutex safety!
    std::thread Ext1([&]()
    {
        for (int K = 0; K < 20; ++K)
        {
            Ecb.AsParallelWriter(9999).CreateEntity(FPositionComp{ 99.0f, static_cast<float>(K), 0.0f });
        }
    });
    std::thread Ext2([&]()
    {
        for (int K = 0; K < 20; ++K)
        {
            Ecb.AsParallelWriter(Pool).CreateEntity(FPositionComp{ 88.0f, static_cast<float>(K), 0.0f });
        }
    });
    Tasks.Wait();
    Ext1.join();
    Ext2.join();

    Reg->Playback(Ecb);
    CHECK(Reg->GetEntityCount() == 2540u);
    CHECK(Reg->HasComponent<FAligned32Comp>(Entities[0]));
    CHECK(Near(Reg->GetComponentConst<FAligned32Comp>(Entities[0])->Data[7], 8.0f));
    CHECK(Near(Reg->GetComponentConst<FPositionComp>(Entities[100])->X, 101.0f));

    // Tombstone stream on RemoveComponent and DestroyPartitionGroup
    CHECK(Reg->RemoveComponent<FVelocityComp>(Entities[0]));
    std::vector<FEcsLifecycleEvent> Events;
    bool bOverflow = false;
    CHECK(Reg->ReadComponentRemovals<FVelocityComp>(Cursor, Events, &bOverflow) == 1u);
    CHECK(!bOverflow && Events[0].Entity == Entities[0]);

    const std::size_t Destroyed = Reg->DestroyPartitionGroup(20);
    CHECK(Destroyed == 500u);
    CHECK(Reg->ReadComponentRemovals<FPositionComp>(Cursor, Events, &bOverflow) == 500u);
    CHECK(!bOverflow);

    CHECK(EcsSvc->DestroyRegistry(Reg));
    return true;
}

// ── 2. Gameplay scene feature ───────────────────────────────────────────────────────────────────

bool TestSceneFeature(Maho::FTaskSystem& Tasks)
{
    using namespace Maho;
    class FMoveRoots final : public IGameplayFeature
    {
    public:
        std::string_view GetName() const noexcept override { return "MoveRoots"; }

        void OnTick(const FGameplayTickContext& Context) override
        {
            if (!Context.Registry || !Context.Tasks) { return; }
            Context.Registry->Query().ScheduleParallel(*Context.Tasks, "MoveRoots",
                [](const FHierarchyComponent& H, FLocalTransform3DComponent& Local)
                {
                    if (!H.Parent.IsValid()) { Local.Value.Position.X += 2.0; }
                });
        }
    };

    TGameplayFramework<ESpaceDimType::Space3D> Game;
    auto* Scene = Game.AddFeature<TSceneFeature<ESpaceDimType::Space3D>>(
        FSceneFeatureDesc{.bSpatialIndex = true, .ParentDestroyPolicy = EParentDestroyPolicy::DestroySubtree});
    CHECK(Scene != nullptr);
    CHECK(Game.AddFeature<FMoveRoots>() != nullptr);
    CHECK(Game.Initialize());
    IECSRegistry* Reg = &Game.GetRegistry();

    const FEntity A = Scene->SpawnNode(FEntityGuid::FromName("A"),
        FTransform3D{ { 8.0, 0.0, 0.0 }, FQuat::FromAxisAngle({ 0.0f, 1.0f, 0.0f }, KPi * 0.5f), { 1.0f, 2.0f, 1.0f } },
        { 4.0f, 1.0f, 0.5f });
    const FEntity B = Scene->SpawnNode(FEntityGuid::FromName("B"),
        FTransform3D{ { 5.0, 0.0, 0.0 }, FQuat::Identity(), { 1.0f, 1.0f, 1.0f } });
    const FEntity C = Scene->SpawnNode(FEntityGuid::FromName("C"),
        FTransform3D{ { 2.0, 0.0, 0.0 }, FQuat::Identity(), { 1.0f, 1.0f, 1.0f } });
    const FEntity D = Scene->SpawnNode(FEntityGuid::FromName("D"),
        FTransform3D{ { 1.0, 0.0, 0.0 }, FQuat::Identity(), { 1.0f, 1.0f, 1.0f } });
    CHECK(A.IsValid() && B.IsValid() && C.IsValid() && D.IsValid());

    // Attach C->B first (C.Depth=1), then reparent B->A: C MUST update to Depth=2!
    CHECK(Scene->SetParent(C, B));
    CHECK(Reg->GetComponentConst<FHierarchyComponent>(C)->Depth == 1u);
    CHECK(Scene->SetParent(B, A));
    CHECK(Reg->GetComponentConst<FHierarchyComponent>(B)->Depth == 1u);
    CHECK(Reg->GetComponentConst<FHierarchyComponent>(C)->Depth == 2u);
    CHECK(Scene->SetParent(D, C));
    CHECK(Reg->GetComponentConst<FHierarchyComponent>(D)->Depth == 3u);

    // Cycle rejection: A cannot become child of D.
    CHECK(!Scene->SetParent(A, D));

    // The earlier feature submits its local write without waiting. All four levels see it this tick.
    FGameplayFrameParams Step{};
    Step.FrameNumber = 2;
    Step.Tasks = &Tasks;
    Tasks.Advance(Step.FrameNumber);
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Scene->GetSpatialIndex() && Scene->GetSpatialIndex()->GetStats().LiveCount == 4);

    // A rotates +X -> -Z (90 deg around +Y), so B(+5,0,0), C(+2,0,0), D(+1,0,0) accumulate along -Z!
    const auto* DW = Reg->GetComponentConst<FWorldTransform3DComponent>(D);
    CHECK(DW != nullptr);
    CHECK(NearD(DW->Absolute.Position.X, 10.0, 1e-2));
    CHECK(NearD(DW->Absolute.Position.Z, -8.0, 1e-2));

    // OBB->AABB check on rotated & scaled A: HalfExtents (4, 1, 0.5) rotated 90 deg around Y + Scale.Y=2 -> (0.5, 2, 4)
    const auto* AB = Reg->GetComponentConst<FSceneBoundsComponent>(A);
    CHECK(AB != nullptr);
    CHECK(Near(AB->RelativeWorldAabb.HalfExtent().X, 0.5f, 1e-2f));
    CHECK(Near(AB->RelativeWorldAabb.HalfExtent().Y, 2.0f, 1e-2f));
    CHECK(Near(AB->RelativeWorldAabb.HalfExtent().Z, 4.0f, 1e-2f));

    // Removing bounds excludes B from both extraction paths, without breaking C and D's transforms.
    CHECK(Reg->RemoveComponent<FSceneBoundsComponent>(B));
    Tasks.Advance(++Step.FrameNumber);
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Scene->GetSpatialIndex()->GetStats().LiveCount == 3);
    const auto* Updated = Reg->GetComponentConst<FWorldTransform3DComponent>(D);
    CHECK(Updated && NearD(Updated->Absolute.Position.X, 12.0, 1e-2) && NearD(Updated->Absolute.Position.Z, -8.0, 1e-2));
    std::vector<FSceneSnapshotItem> Visible;
    const FEntity Candidates[]{ B, D };
    Scene->ExtractSnapshotForEntities(Candidates, Visible);
    CHECK(Visible.size() == 1 && Visible.front().Entity == D);
    Scene->ExtractSnapshotInBox({ { -100, -100, -100 }, { 100, 100, 100 } }, Visible);
    CHECK(Visible.size() == 3);
    for (const auto& Item : Visible) { CHECK(Item.Entity != B); }

    // DestroySubtree removes B, C, D and cleans GUID map
    CHECK(Scene->DestroyNode(B));
    CHECK(!Reg->IsAlive(B) && !Reg->IsAlive(C) && !Reg->IsAlive(D));
    CHECK(Reg->IsAlive(A));
    CHECK(!Scene->FindEntityByGuid(FEntityGuid::FromName("C")).IsValid());

    Tasks.Advance(++Step.FrameNumber);
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Scene->GetSpatialIndex()->GetStats().LiveCount == 1);

    // Breadth and depth boundaries exercise both subtree removal and rejected edits.
    FEntity Deepest = A;
    for (std::uint32_t Depth = 1; Depth <= 128; ++Depth)
    {
        const auto Next = Scene->SpawnNode({}, {});
        CHECK(Next.IsValid() && Scene->SetParent(Next, Deepest));
        Deepest = Next;
    }
    const auto Overflow = Scene->SpawnNode({}, {});
    CHECK(Overflow.IsValid() && !Scene->SetParent(Overflow, Deepest));
    CHECK(!Scene->GetParent(Overflow).IsValid() && !Scene->SetParent(A, Overflow));
    for (std::size_t I = 0; I < 2048; ++I)
    {
        const auto Sibling = Scene->SpawnNode({}, {});
        CHECK(Sibling.IsValid() && Scene->SetParent(Sibling, A));
    }
    CHECK(Scene->DestroyNode(A) && !Reg->IsAlive(Deepest));
    CHECK(Reg->GetEntityCount() == 1 && Reg->IsAlive(Overflow));
    return true;
}

bool TestOriginJoin(Maho::FTaskSystem& Tasks)
{
    using namespace Maho;
    struct FReader final : IGameplayFeature
    {
        std::string_view GetName() const noexcept override { return "PreviousOrigin"; }
        void OnBeginFrame(const FGameplayTickContext& Ctx) override
        {
            auto* Token = Ctx.Registry->GetComponentLedgerToken<FWorldOriginState>();
            const auto* Previous = std::as_const(*Ctx.Registry).GetSingleton<FWorldOriginState>();
            if (!Previous || !Token || !Ctx.Tasks) { Ctx.Fail(); return; }
            if (!Ctx.Tasks->AddTask("Origin.Read", [&](FTaskBuilder& Builder)
            {
                (void)Builder.Read(*Token);
                return Ctx.CheckedTask([Previous] { return Previous->Origin == FVec3d{}; });
            }).IsValid()) { Ctx.Fail(); }
        }
    };
    TGameplayFramework<ESpaceDimType::Space3D> Game;
    FSceneFeatureDesc Config{};
    Config.OriginPolicy = ELwcPolicyType::TileRebase;
    Config.LwcRebaseThreshold = 512;
    CHECK(Game.AddFeature<FReader>() && Game.AddFeature<TSceneFeature<ESpaceDimType::Space3D>>(Config));
    CHECK(Game.Initialize());
    Tasks.Advance(Tasks.Frame() + 1);
    CHECK(Game.Tick({.FocusWorldPos = {200000, 0, 0}, .Tasks = &Tasks}) == EGameplayTickResult::Success);
    const auto* Current = std::as_const(Game.GetRegistry()).GetSingleton<FWorldOriginState>();
    CHECK(Current && Current->Origin == Game.GetOrigin() && Current->Origin.X > 0);
    return true;
}

bool TestSceneReattach()
{
    using namespace Maho;
    constexpr auto Dim = ESpaceDimType::Space2_5D;
    TSceneFeature<Dim> Scene({.bSpatialIndex = true, .bEditingLeases = true});
    TGameplayFramework<Dim> Game;
    CHECK(Game.Initialize());
    CHECK(Game.AttachExternalFeature(&Scene));
    auto& Store = Game.GetRegistry();
    CHECK(Game.Tick({}) == EGameplayTickResult::Success);
    const auto Published = Store.GetWriteVersion();
    CHECK(Game.Tick({}) == EGameplayTickResult::Success && Store.GetWriteVersion() == Published + 1);
    Scene.GetOriginTracker().Configure(ELwcPolicyType::Disabled, ERebaseAxisMaskType::XYZ, 2048);
    CHECK(Game.Tick({}) == EGameplayTickResult::Success);
    const auto* Origin = std::as_const(Store).GetSingleton<FWorldOriginState>();
    CHECK(Origin && Origin->TileSize == 2048);
    auto* Index = Scene.GetSpatialIndex();
    CHECK(Index);
    auto Foreign = Index->Insert({ { -2, -2, -2 }, { -1, -1, -1 } }, 41u);
    CHECK(Foreign.IsValid() && Scene.GetLeaseSession());
    CHECK(!Game.AddFeature<TSceneFeature<Dim>>());
    CHECK(Game.GetFeatureCount() == 1);

    const auto Guid = FEntityGuid::FromName("Balcony");
    const auto Parent = Scene.SpawnNode(FEntityGuid::FromName("Tower"),
        FTransform2_5D{ { 10, 20 }, 3, KPi * 0.5f, { 2, 1, 3 }, 4 });
    const auto Child = Scene.SpawnNode(Guid, FTransform2_5D{ { 5, 0 }, 1, 0, { 1, 1, 1 }, 2 });
    CHECK(Parent.IsValid() && Child.IsValid() && Scene.SetParent(Child, Parent));
    CHECK(!Scene.SpawnNode(Guid, {}).IsValid());
    FGameplayFrameParams Step{};
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Index->IsValid(Foreign) && Index->GetStats().LiveCount == 3);
    const FEntity Candidates[]{ Child };
    std::vector<FSceneSnapshotItem> Snapshot;
    Scene.ExtractSnapshotForEntities(Candidates, Snapshot);
    CHECK(Snapshot.size() == 1 && Snapshot[0].FloorLayer == 6);
    CHECK(Near(Snapshot[0].RelativePosition.X, 10) && Near(Snapshot[0].RelativePosition.Y, 30)
        && Near(Snapshot[0].RelativePosition.Z, 6));

    CHECK(Game.DetachExternalFeature(&Scene));
    CHECK(!Scene.GetSpatialIndex() && !Scene.GetLeaseSession());
    CHECK(GetSpatialAccelService()->GetIndexCount() == 0);
    CHECK(Game.GetRegistry().IsAlive(Parent) && Game.GetRegistry().IsAlive(Child));
    CHECK(Game.AttachExternalFeature(&Scene));
    CHECK(Scene.FindEntityByGuid(Guid) == Child && Scene.GetParent(Child) == Parent);
    Index = Scene.GetSpatialIndex();
    CHECK(Index && Scene.GetLeaseSession());
    Foreign = Index->Insert({ { -2, -2, -2 }, { -1, -1, -1 } }, 41u);
    CHECK(Foreign.IsValid());
    std::vector<FEntity> Children;
    Scene.GetChildren(Parent, Children);
    CHECK(Children.size() == 1 && Children.front() == Child);
    ++Step.FrameNumber;
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Index->IsValid(Foreign) && Index->GetStats().LiveCount == 3);
    Scene.ExtractSnapshotForEntities(Candidates, Snapshot);
    CHECK(Snapshot.size() == 1 && Snapshot[0].FloorLayer == 6 && Snapshot[0].Guid == Guid);
    CHECK(Scene.DestroyNode(Parent));
    ++Step.FrameNumber;
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(!Scene.GetParent(Child).IsValid() && Scene.FindEntityByGuid(Guid) == Child);
    CHECK(Index->IsValid(Foreign) && Index->GetStats().LiveCount == 2);
    Scene.ExtractSnapshotForEntities(Candidates, Snapshot);
    CHECK(Snapshot.size() == 1 && Near(Snapshot[0].RelativePosition.X, 5) && Near(Snapshot[0].RelativePosition.Z, 1));

    // Detach, retire a parent via ECS and reuse its slot. The old generation must not regain a child.
    auto& Reg = Game.GetRegistry();
    const auto Root = Scene.SpawnNode({}, {});
    CHECK(Root.IsValid() && Scene.SetParent(Child, Root));
    CHECK(Game.DetachExternalFeature(&Scene) && Reg.DestroyEntity(Root));
    FSceneBoundsComponent Unrelated{};
    Unrelated.RelativeWorldAabb = {{0, 0, 0}, {1, 1, 1}};
    CHECK(Reg.CreateEntity(Unrelated).IsValid());
    CHECK(Game.AttachExternalFeature(&Scene) && !Scene.GetParent(Child).IsValid());
    Index = Scene.GetSpatialIndex();
    CHECK(Index && Scene.GetLeaseSession());
    Foreign = Index->Insert({ { -2, -2, -2 }, { -1, -1, -1 } }, 41u);
    CHECK(Foreign.IsValid());
    CHECK(Reg.GetComponentConst<FHierarchyComponent>(Child)->Depth == 0);
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Index->IsValid(Foreign) && Index->GetStats().LiveCount == 2);
    const auto Updates = Scene.GetStats().PropagationCount;
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Scene.GetStats().PropagationCount == Updates && Scene.GetStats().LastUpdatedNodeCount == 0);
    CHECK(Reg.RemoveComponent<FLocalTransform2_5DComponent>(Child));
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Index->IsValid(Foreign) && Index->GetStats().LiveCount == 1 && !Scene.FindEntityByGuid(Guid).IsValid());
    Reg.Clear();
    CHECK(!Game.AddFeature<TSceneFeature<Dim>>());
    CHECK(Game.GetFeatureCount() == 1 && Scene.SpawnNode(Guid, {}).IsValid());
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Index->IsValid(Foreign) && Index->GetStats().LiveCount == 2);
    return true;
}

bool TestSceneWithoutSpatialIndex()
{
    using namespace Maho;
    TSceneFeature<ESpaceDimType::Space2D> Scene;
    TSceneFeature<ESpaceDimType::Space3D> Wrong;
    TGameplayFramework<ESpaceDimType::Space2D> Game;
    // A dimension mismatch must roll back the first feature even without an index to inspect.
    CHECK(Game.AttachExternalFeature(&Scene));
    CHECK(Game.AttachExternalFeature(&Wrong));
    CHECK(!Game.Initialize());
    CHECK(!Game.IsInitialized() && Game.GetFeatureCount() == 0);
    CHECK(Game.Initialize() && !Scene.GetSpatialIndex());
    CHECK(!Game.AttachExternalFeature(&Wrong));
    CHECK(Game.AttachExternalFeature(&Scene));
    auto& Registry = Game.GetRegistry();
    const auto RootGuid = FEntityGuid::FromName("Root");
    const auto Root = Registry.CreateEntity(FEntityGuidComponent{ RootGuid }, FHierarchyComponent{},
        FLocalTransform2DComponent{ FTransform2D{ { 20, 0 } } }, FWorldTransform2DComponent{});
    CHECK(Root.IsValid() && Scene.TrackExistingEntity(Root) && Scene.FindEntityByGuid(RootGuid) == Root);
    const auto Node = Scene.SpawnNode(FEntityGuid::FromName("Sprite"), FTransform2D{ { 1, 2 } });
    CHECK(Node.IsValid() && Scene.SetParent(Node, Root));
    auto* Local = Registry.GetComponent<FLocalTransform2DComponent>(Node);
    CHECK(Local);
    Local->Value.Position.X = 80;
    CHECK(Game.Tick({}) == EGameplayTickResult::Success);
    std::vector<FSceneSnapshotItem> Snapshot;
    Scene.ExtractSnapshotInBox({ { 99, 1, 5 }, { 101, 3, 6 } }, Snapshot);
    CHECK(Snapshot.size() == 1 && Snapshot[0].Entity == Node && Near(Snapshot[0].RelativePosition.X, 100));

    // A sleeping parent still supplies the pose of its active child, without reactivating its group.
    CHECK(Registry.SetEntityPartitionGroup(Root, 77));
    Registry.SetPartitionGroupActive(77, false);
    CHECK(Game.Tick({}) == EGameplayTickResult::Success);
    CHECK(Registry.GetEntityPartitionGroup(Root) == 77);
    auto* ParentLocal = Registry.GetComponent<FLocalTransform2DComponent>(Root);
    CHECK(ParentLocal);
    ParentLocal->Value.Position.X = 70;
    CHECK(Game.Tick({}) == EGameplayTickResult::Success);
    CHECK(!Registry.IsPartitionGroupActive(77));
    CHECK(Registry.GetComponentConst<FWorldTransform2DComponent>(Node));
    CHECK(Registry.GetComponentConst<FWorldTransform2DComponent>(Node)->Absolute.Position.X == 150.0);
    Scene.ExtractSnapshotInBox({ { 69, -1, -1 }, { 151, 3, 1 } }, Snapshot);
    CHECK(Snapshot.size() == 1 && Snapshot.front().Entity == Node);
    Registry.SetPartitionGroupActive(77, true);
    CHECK(Game.Tick({}) == EGameplayTickResult::Success);
    Scene.ExtractSnapshotInBox({ { 69, -1, -1 }, { 151, 3, 1 } }, Snapshot);
    // The hand-authored root has no bounds and does not participate in spatial extraction.
    CHECK(Snapshot.size() == 1 && Snapshot.front().Entity == Node);
    return true;
}

// ── 3. SpatialAccel v2: ABA Safety, 3D BVH Balance, Frustum, Ray Edge Cases, SelfPairs ──────────

bool TestSpatialAccelV2()
{
    using namespace Maho;
    auto SpatialSvc = GetSpatialAccelService();
    CHECK(SpatialSvc);

    FSpatialIndexDesc Desc{};
    Desc.Dimension       = ESpaceDimType::Space3D;
    Desc.InitialCapacity = 512;
    Desc.Name            = "Test3DBvh";
    ISpatialIndex* Tree  = SpatialSvc->CreateIndex(Desc);
    CHECK(Tree != nullptr);

    // ABA protection: delete proxy -> reuse slot -> old handle MUST be rejected!
    const FSpatialProxyHandle OldH = Tree->Insert(FAabb3{ { 0, 0, 0 }, { 1, 1, 1 } }, 1001, 1ull);
    CHECK(OldH.IsValid() && Tree->IsValid(OldH));
    CHECK(Tree->Remove(OldH));
    CHECK(!Tree->IsValid(OldH));

    const FSpatialProxyHandle NewH = Tree->Insert(FAabb3{ { 10, 0, 0 }, { 11, 1, 1 } }, 2002, 1ull);
    CHECK(NewH.Index == OldH.Index && NewH.Generation != OldH.Generation);
    CHECK(Tree->Update(OldH, FAabb3{ { 5, 5, 5 }, { 6, 6, 6 } }) == ESpatialUpdateResult::InvalidHandleOrBounds);
    CHECK(!Tree->Remove(OldH));
    CHECK(Tree->IsValid(NewH));
    CHECK(Tree->Remove(NewH));
    for (int I = 0; I < 4096; ++I)
    {
        const auto H = Tree->Insert(FAabb3{{0,0,0}, {1,1,1}}, I, 1);
        CHECK(H.IsValid() && Tree->IsValid(H) && !Tree->IsValid(OldH) && !Tree->IsValid(NewH));
        if (I % 2) { Tree->Clear(); }
        else { CHECK(Tree->Remove(H)); }
        CHECK(!Tree->IsValid(H));
    }

    std::vector<FSpatialBvhNode> Flat(1);
    CHECK(Tree->ExportHierarchy(Flat) && Flat.empty());
    const auto Single = Tree->Insert(FAabb3{{0,0,0}, {1,1,1}}, 1234, 8);
    CHECK(Tree->ExportHierarchy(Flat) && Flat.size() == 1 && Flat[0].End == 1);
    CHECK(Flat[0].UserData == 1234 && Flat[0].LayerBits == 8 && Flat[0].Proxy.Index == Single.Index);
    CHECK(Tree->Remove(Single) && Flat[0].Proxy.Generation == Single.Generation);
    // Insert 600 primitives in 3D to exercise Balance() rotations thoroughly!
    std::vector<FSpatialProxyHandle> Handles;
    Handles.reserve(600);
    for (int I = 0; I < 600; ++I)
    {
        const float X = static_cast<float>(I) * 2.0f;
        const float Y = static_cast<float>(I % 17) * 1.5f;
        const float Z = -10.0f - static_cast<float>(I % 13) * 2.0f;
        const std::uint64_t Layer = (I % 2 == 0) ? (1ull << 0) : (1ull << 1);
        const auto H = Tree->Insert(FAabb3{ { X, Y, Z }, { X + 1.0f, Y + 1.0f, Z + 1.0f } },
            static_cast<std::uint64_t>(I + 1), Layer);
        CHECK(H.IsValid());
        Handles.push_back(H);
    }
    const FSpatialIndexStats Stats = Tree->GetStats();
    CHECK(Stats.LiveCount == 600u);
    CHECK(Stats.MaxDepth <= 16u); // Balanced BVH for 600 leaves must not degenerate (log2(600) ~= 10)

    CHECK(Tree->ExportHierarchy(Flat) && Flat.size() == 1199 && Flat.front().End == Flat.size());
    std::size_t Exported = 0;
    for (std::size_t I = 0; I < Flat.size(); ++I)
    {
        const auto& Node = Flat[I];
        CHECK(Node.End > I && Node.End <= Flat.size() && Node.Bounds.IsValid());
        if (Node.Proxy.IsValid())
        {
            std::uint64_t User = 0;
            CHECK(Node.End == I + 1 && Tree->GetUserData(Node.Proxy, User) && Node.UserData == User);
            ++Exported;
        }
        else
        {
            CHECK(I + 1 < Node.End && Flat[I + 1].End < Node.End);
            CHECK(Flat[Flat[I + 1].End].End == Node.End);
        }
    }
    CHECK(Exported == Handles.size());

    // Update unambiguous return: small move stays inside loose box -> SkippedNoReinsert; big jump -> Reinserted
    CHECK(Tree->Update(Handles[0], FAabb3{ { 0.05f, 0.0f, -10.0f }, { 1.05f, 1.0f, -9.0f } })
        == ESpatialUpdateResult::SkippedNoReinsert);
    CHECK(Tree->Update(Handles[0], FAabb3{ { 0.0f, 0.0f, -10.0f }, { 1.0f, 1.0f, -9.0f } })
        == ESpatialUpdateResult::SkippedNoReinsert);
    CHECK(Tree->Update(Handles[1], FAabb3{ { 0.5f, 0.5f, -9.5f }, { 1.5f, 1.5f, -8.5f } })
        == ESpatialUpdateResult::Reinserted);

    // Self-pair overlap (Handles[0] and Handles[1] now overlap)
    std::vector<std::pair<std::uint64_t, std::uint64_t>> Pairs;
    Tree->QuerySelfPairs(Pairs);
    CHECK(!Pairs.empty());
    bool bFound01 = false;
    for (const auto& P : Pairs)
    {
        CHECK(P.first != P.second);
        if (P.first == 1 && P.second == 2) { bFound01 = true; }
    }
    CHECK(bFound01);

    // Ray edge cases: negative TMin, NaN rejection, zero-direction rejection, QueryRayAll ordering
    FSpatialHit Hit{};
    CHECK(Tree->QueryRay(FRay3{ { 0.5f, 0.5f, -5.0f }, { 0.0f, 0.0f, 1.0f }, -10.0f, 10.0f }, Hit));
    CHECK(Hit.ParamT < 0.0f && Hit.UserData == 1u); // Hit behind origin via negative TMin!

    const float Nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(!Tree->QueryRay(FRay3{ { 0.5f, 0.5f, -9.5f }, { 0.0f, 0.0f, 0.0f }, 0.0f, 10.0f }, Hit)); // zero dir rejected
    CHECK(!Tree->QueryRay(FRay3{ { 0.5f, 0.5f, -9.5f }, { 1.0f, 0.0f, 0.0f }, Nan, 10.0f }, Hit));  // NaN rejected

    std::vector<FSpatialHit> AllHits;
    Tree->QueryRayAll(FRay3{ { -5.0f, 0.5f, -9.5f }, { 1.0f, 0.0f, 0.0f }, 0.0f, 100.0f }, AllHits);
    CHECK(AllHits.size() >= 2u);
    for (std::size_t I = 1; I < AllHits.size(); ++I)
    {
        CHECK(AllHits[I - 1].ParamT <= AllHits[I].ParamT);
    }

    // Frustum query + LayerMask
    const FMat4 View = FMat4::LookAt({ 0.5f, 0.5f, 0.0f }, { 0.5f, 0.5f, -1.0f }, { 0.0f, 1.0f, 0.0f });
    const FMat4 Proj = FMat4::Perspective(KPi * 0.5f, 1.0f, 1.0f, 50.0f, EClipDepthRangeType::ReverseZeroToOne);
    const FFrustum Frustum = FFrustum::FromViewProjection(Proj * View, EClipDepthRangeType::ReverseZeroToOne);
    std::vector<std::uint64_t> VisLayer0;
    Tree->QueryFrustum(Frustum, VisLayer0, 1ull << 0);
    CHECK(!VisLayer0.empty());
    CHECK(std::find(VisLayer0.begin(), VisLayer0.end(), 1ull) != VisLayer0.end());
    CHECK(std::find(VisLayer0.begin(), VisLayer0.end(), 2ull) == VisLayer0.end()); // Layer 1 filtered out!

    // QuerySphere & ShiftOrigin
    std::vector<std::uint64_t> SphHits;
    Tree->QuerySphere({ 0.5f, 0.5f, -9.5f }, 0.5f, SphHits);
    CHECK(SphHits.size() >= 2u);

    CHECK(Tree->ShiftOrigin({ 100.0, 0.0, 0.0 }));
    Tree->QuerySphere({ -99.5f, 0.5f, -9.5f }, 0.5f, SphHits);
    CHECK(SphHits.size() >= 2u);

    CHECK(SpatialSvc->DestroyIndex(Tree));
    return true;
}

// ── 4. WorldPartition v2: HLOD Unload No-Zombie, LoadGen Failure, Multi-Source, SpatialHash ─────

struct FRecordingSink final : public Maho::ICellActivationSink
{
    Maho::IWorldPartitionSession* Session       = nullptr;
    bool                          bSyncLoad     = false;
    bool                          bRefuseNext   = false;
    std::uint64_t                 LastLoadGen   = 0;
    std::vector<std::string>      Trace;

    bool OnCellLoadRequested(const Maho::FCellKey& Key, const Maho::FCellDescriptor&, std::uint64_t LoadGen) override
    {
        LastLoadGen = LoadGen;
        Trace.push_back("Load");
        if (bSyncLoad && Session != nullptr)
        {
            // Verify synchronous NotifyCellLoaded inside OnCellLoadRequested succeeds!
            return Session->NotifyCellLoaded(Key, LoadGen);
        }
        return true;
    }

    bool OnCellActivateRequested(const Maho::FCellKey&, const Maho::FCellDescriptor&) override
    {
        if (bRefuseNext)
        {
            bRefuseNext = false;
            Trace.push_back("ActRefused");
            return false;
        }
        Trace.push_back("Activate");
        return true;
    }

    void OnCellDeactivateRequested(const Maho::FCellKey&) override { Trace.push_back("Deactivate"); }
    void OnCellUnloadRequested(const Maho::FCellKey&) override     { Trace.push_back("Unload"); }
};

bool TestWorldPartitionV2()
{
    using namespace Maho;
    auto WpFactory = GetWorldPartitionFactory();
    CHECK(WpFactory);
    IWorldPartitionSession* Wp = WpFactory->CreateSession("WpV2Test");
    CHECK(Wp != nullptr);

    FGridDesc Grid{};
    Grid.Name         = "Main";
    Grid.AxisPlane    = EPartitionAxisPlaneType::XZ_Horizontal;
    Grid.CellSize     = 100.0;
    Grid.LoadingRange = 150.0;
    CHECK(Wp->RegisterGrid(Grid));

    // QueryCellsAt on empty world MUST return 0 (no phantom keys!).
    std::vector<FCellKey> AtHits;
    Wp->QueryCellsAt({ 50.0, 0.0, 50.0 }, AtHits);
    CHECK(AtHits.empty());

    // DataLayer fail-closed on unregistered bit + Epoch bump on Register
    CHECK(Wp->GetDataLayerEpoch() == 0u);
    CHECK(Wp->RegisterDataLayer({ "QuestA", "", 1u, EDataLayerStateType::Activated }));
    CHECK(Wp->GetDataLayerEpoch() == 1u);

    // Register HLOD layer & source cell
    FHlodLayerDesc Hlod{};
    Hlod.Name         = "HLOD0";
    Hlod.GridName     = "Main";
    Hlod.CellSize     = 200.0;
    Hlod.LoadingRange = 600.0;
    CHECK(Wp->RegisterHlodLayer(Hlod));
    const std::int32_t HlodIdx = Wp->FindHlodLayer("HLOD0");
    CHECK(HlodIdx == 0);

    FCellDescriptor Cell0{};
    Cell0.Key            = { 0, 0, 0, 0, 0 };
    Cell0.Bounds         = { { 0, -100, 0 }, { 100, 100, 100 } };
    Cell0.HlodLayerIndex = HlodIdx;
    CHECK(Wp->RegisterCell(Cell0));

    // Register cell with unregistered DataLayer bit 7 -> must stay Unloaded (fail-closed!)
    FCellDescriptor UnregDlCell{};
    UnregDlCell.Key           = { 0, 0, 1, 0, 0 };
    UnregDlCell.Bounds        = { { 100, -100, 0 }, { 200, 100, 100 } };
    UnregDlCell.DataLayerMask = (1ull << 7);
    CHECK(Wp->RegisterCell(UnregDlCell));

    const FCellKey ProxyKey = Wp->ComputeHlodProxyCellKey(Cell0.Key, HlodIdx);
    CHECK(Wp->IsHlodProxyCell(ProxyKey));

    FRecordingSink Sink{};
    Sink.Session   = Wp;
    Sink.bSyncLoad = true;
    Wp->SetActivationSink(&Sink);

    // 1. Place source at distance 400 (inside HLOD range 600, outside Cell0 range 150) -> HLOD proxy activates.
    FStreamingSourceDesc Src{};
    Src.Name      = "Cam";
    Src.Location  = { 400.0, 0.0, 50.0 };
    Src.bActivate = true;
    Wp->SetStreamingSources({ &Src, 1 });
    Wp->UpdateStreaming(8, 8, 8); // Sync-loads ProxyKey
    Wp->UpdateStreaming(8, 8, 8); // Activates ProxyKey
    CHECK(Wp->GetCellState(ProxyKey) == ECellStateType::Activated);
    CHECK(Wp->GetCellState(UnregDlCell.Key) == ECellStateType::Unloaded);

    // 2. Move source far out of HLOD range (5000 m) -> Proxy MUST Deactivate THEN Unload -> stay Unloaded (NO ZOMBIE!).
    Sink.Trace.clear();
    Src.Location = { 5000.0, 0.0, 50.0 };
    Wp->SetStreamingSources({ &Src, 1 });
    Wp->UpdateStreaming(8, 8, 8);
    CHECK(Wp->GetCellState(ProxyKey) == ECellStateType::Unloaded);
    CHECK(Sink.Trace.size() == 2u && Sink.Trace[0] == "Deactivate" && Sink.Trace[1] == "Unload");

    // 3. Multi-source bActivate OR test: closer preload source (bActivate=false) + farther player (bActivate=true)
    FStreamingSourceDesc Preload{};
    Preload.Name      = "Preload";
    Preload.Location  = { 50.0, 0.0, 50.0 };
    Preload.bActivate = false;
    FStreamingSourceDesc Player{};
    Player.Name       = "Player";
    Player.Location   = { 120.0, 0.0, 50.0 };
    Player.bActivate  = true;
    const FStreamingSourceDesc Both[2] = { Preload, Player };
    Wp->SetStreamingSources(Both);
    Wp->UpdateStreaming(8, 8, 8); // Loads Cell0
    Wp->UpdateStreaming(8, 8, 8); // Activates Cell0 (Player's bActivate=true wins!)
    CHECK(Wp->GetCellState(Cell0.Key) == ECellStateType::Activated);

    // 4. Async LoadGeneration & NotifyCellLoadFailed recovery
    Sink.bSyncLoad = false;
    FCellDescriptor CellFail{};
    CellFail.Key    = { 0, 0, 2, 0, 0 };
    CellFail.Bounds = { { 200, -100, 0 }, { 300, 100, 100 } };
    CHECK(Wp->RegisterCell(CellFail));
    Player.Location = { 250.0, 0.0, 50.0 };
    Wp->SetStreamingSources({ &Player, 1 });
    Wp->UpdateStreaming(8, 8, 8);
    CHECK(Wp->GetCellState(CellFail.Key) == ECellStateType::Loading);
    const std::uint64_t Gen1 = Wp->GetCellLoadGeneration(CellFail.Key);
    CHECK(Gen1 > 0u);
    // Stale generation is rejected
    CHECK(!Wp->NotifyCellLoaded(CellFail.Key, Gen1 + 999u));
    CHECK(Wp->GetCellState(CellFail.Key) == ECellStateType::Loading);
    // Failure returns cell cleanly to Unloaded so next tick can retry
    CHECK(Wp->NotifyCellLoadFailed(CellFail.Key, Gen1));
    CHECK(Wp->GetCellState(CellFail.Key) == ECellStateType::Unloaded);

    // 5. LevelInstancePacker exact bounds (default Header.Bounds is empty -> computes real world cell!)
    FLevelInstanceDesc LiHeader{};
    LiHeader.InstanceGuid = FEntityGuid::FromName("VillageCluster");
    LiHeader.Name         = "Village";
    LiHeader.GridName     = "Main";
    const FLevelInstancePlacement Placements[2] = {
        { { 1, 10 }, { 2, 20 }, { 1050.0, 0.0, 550.0 }, {}, { 1, 1, 1 }, FEntityGuid::FromName("House1") },
        { { 1, 10 }, { 2, 20 }, { 1060.0, 0.0, 560.0 }, {}, { 1, 1, 1 }, FEntityGuid::FromName("House2") },
    };
    FLevelInstanceDesc Packed{};
    FLevelInstancePackStats PackStats{};
    CHECK(PackLevelInstanceClusters(LiHeader, Placements, Packed, &PackStats));
    CHECK(Packed.Bounds.IsValid() && NearD(Packed.Bounds.Min.X, 1050.0));
    CHECK(Wp->RegisterLevelInstance(Packed));
    FCellKey LiKey{};
    CHECK(Wp->TryGetLevelInstanceCellKey(LiHeader.InstanceGuid, LiKey));
    CHECK(LiKey.CoordX == 10 && LiKey.CoordY == 5); // Placed at (1050, 550) -> cell (10, 5), NOT (0, 0)!
    const FLevelInstancePackStats SessionLiStats = Wp->GetLevelInstanceStats();
    CHECK(SessionLiStats.DistinctMeshCount == 1u && SessionLiStats.DistinctMaterialCount == 1u);

    // A late completion from a previous world must not match the same cell after Reset.
    std::uint64_t Previous = 0;
    for (int Pass = 0; Pass < 2; ++Pass)
    {
        Wp->Reset();
        CHECK(Wp->RegisterGrid(Grid));
        CHECK(Wp->RegisterCell(CellFail));
        Wp->SetActivationSink(&Sink);
        Wp->SetStreamingSources({ &Player, 1 });
        Wp->UpdateStreaming(8, 8, 8);
        CHECK(Wp->GetCellState(CellFail.Key) == ECellStateType::Loading);
        const auto Current = Wp->GetCellLoadGeneration(CellFail.Key);
        CHECK(Current != 0);
        CHECK(!Wp->NotifyCellLoaded(CellFail.Key, 0));
        CHECK(!Wp->NotifyCellLoadFailed(CellFail.Key, 0));
        CHECK(Wp->GetCellState(CellFail.Key) == ECellStateType::Loading);
        if (Previous != 0)
        {
            CHECK(!Wp->NotifyCellLoadFailed(CellFail.Key, Previous));
            CHECK(!Wp->NotifyCellLoaded(CellFail.Key, Previous));
            CHECK(Wp->GetCellState(CellFail.Key) == ECellStateType::Loading);
            CHECK(Wp->NotifyCellLoaded(CellFail.Key, Current));
            CHECK(!Wp->NotifyCellLoaded(CellFail.Key, Current));
            CHECK(!Wp->NotifyCellLoadFailed(CellFail.Key, Current));
        }
        Previous = Current;
    }

    CHECK(WpFactory->DestroySession(Wp));
    return true;
}

// ── 5. SpatialLease v2: Atomic Multithreaded CAS, Half-Open Faces, Isolation ────────────────────

bool TestSpatialLeaseV2()
{
    using namespace Maho;
    auto LeaseSvc = GetSpatialLeaseService();
    CHECK(LeaseSvc);

    ISpatialLeaseSession* WorldA = LeaseSvc->CreateSession("WorldA");
    ISpatialLeaseSession* WorldB = LeaseSvc->CreateSession("WorldB");
    CHECK(WorldA != nullptr && WorldB != nullptr);

    // Touching regions [0, 100) and [100, 200) -> NO shared-face mutual lockout at X == 100!
    const FLeaseHandle Alice = WorldA->AcquireRegionLease("Alice", FBox3d{ { 0, 0, 0 }, { 100, 100, 100 } }, 1000, 100);
    const FLeaseHandle Bob   = WorldA->AcquireRegionLease("Bob",   FBox3d{ { 100, 0, 0 }, { 200, 100, 100 } }, 1000, 100);
    CHECK(Alice.IsValid() && Bob.IsValid());

    const FEntityGuid FaceEnt = FEntityGuid::FromName("BorderPost");
    FLeaseConflict Conflict{};
    // X == 100 belongs to Bob's [100, 200), NOT Alice's [0, 100).
    CHECK(WorldA->TryCommitWrite("Alice", FaceEnt, { 100.0, 50.0, 50.0 }, 0, 100, &Conflict) == 0u);
    CHECK(Conflict.ConflictType == ELeaseConflictType::HeldByOther);
    CHECK(WorldA->TryCommitWrite("Bob", FaceEnt, { 100.0, 50.0, 50.0 }, 0, 100, &Conflict) == 1u);

    // ActorId auth on ReleaseLease: Alice cannot release Bob's handle!
    CHECK(!WorldA->ReleaseLease("Alice", Bob));
    CHECK(WorldA->ReleaseLease("Bob", Bob));

    // Per-session isolation: WorldB has zero conflicts with WorldA's Alice lease.
    CHECK(WorldB->AcquireRegionLease("Charlie", FBox3d{ { 0, 0, 0 }, { 100, 100, 100 } }, 1000, 100).IsValid());

    // Multithreaded atomic CAS contention: 4 threads compete on ExpectedRevision = 0 -> EXACTLY ONE wins!
    const FEntityGuid Contested = FEntityGuid::FromName("ContestedEntity");
    std::atomic<int> Winners{ 0 };
    std::vector<std::thread> Threads;
    for (int T = 0; T < 4; ++T)
    {
        Threads.emplace_back([&, T]()
        {
            const std::string Actor = "Worker" + std::to_string(T);
            if (WorldB->TryCommitWrite(Actor, Contested, { 500.0, 0.0, 0.0 }, 0, 200) == 1u)
            {
                Winners.fetch_add(1, std::memory_order_acq_rel);
            }
        });
    }
    for (auto& Th : Threads) { Th.join(); }
    CHECK(Winners.load() == 1);
    CHECK(WorldB->GetEntityRevision(Contested) == 1u);

    CHECK(LeaseSvc->DestroySession(WorldA));
    CHECK(LeaseSvc->DestroySession(WorldB));
    return true;
}

// ── 6. TGameplayFramework<Space3D> Full E2E + Fault Injection ────────────────────────
// The gameplay framework drives scene synchronization. Cell persistence stays project-specific.

bool TestOpenWorldFrameworkE2E(Maho::FTaskSystem& Tasks)
{
    using namespace Maho;

    struct FProjectStreamRole
    {
        bool          bCellScoped = true;
        bool          bDirty      = false;
        std::uint64_t StateWord   = 0;
    };

    struct FProjectCellBlueprint
    {
        FEntityGuid   Guid{};
        bool          bCellScoped      = true;
        FTransform3D  Transform{};
        FVec3         LocalHalfExtents{ 0.5f, 0.5f, 0.5f };
        std::uint64_t InitialStateWord = 0;
    };

    struct FProjectEntityDelta
    {
        FEntityGuid   Guid{};
        std::uint64_t StateWord = 0;
        FVec3d        Position{};
    };

    // Callback captures outlive the framework, including early returns from failed checks.
    std::map<FCellKey, std::vector<FProjectEntityDelta>> SavedDeltas;
    std::atomic<int> LoadAttempts{ 0 };
    TGameplayFramework<ESpaceDimType::Space3D> OpenWorld;
    FSceneFeatureDesc Config{};
    Config.bSpatialIndex = true;
    Config.bWorldPartition = true;
    Config.OriginPolicy = ELwcPolicyType::TileRebase;
    Config.LwcRebaseThreshold = 512.0;
    auto* Scene = OpenWorld.AddFeature<TSceneFeature<ESpaceDimType::Space3D>>(Config);
    CHECK(Scene && OpenWorld.Initialize({"OpenWorld200km"}));
    CHECK(Scene->GetSpatialIndex() != nullptr);
    CHECK(Scene->GetPartition() != nullptr);
    CHECK(Scene->GetStreamingBridge() != nullptr);


    FGridDesc Grid{};
    Grid.Name         = "Main";
    Grid.AxisPlane    = EPartitionAxisPlaneType::XZ_Horizontal;
    Grid.CellSize     = 256.0;
    Grid.LoadingRange = 400.0;
    CHECK(Scene->GetPartition()->RegisterGrid(Grid));

    // Register a far-away cell at ~200 km (X = 200000..200256)
    const FCellKey FarKey{ 0, 0, 781, 0, 0 }; // 781 * 256 = 199936 .. 200192
    FCellDescriptor FarCell{};
    FarCell.Key    = FarKey;
    FarCell.Bounds = { { 199936.0, -50.0, 0.0 }, { 200192.0, 50.0, 256.0 } };
    CHECK(Scene->GetPartition()->RegisterCell(FarCell));

    const FEntityGuid ChestGuid = FEntityGuid::FromName("FarChest");
    const FEntityGuid NpcGuid   = FEntityGuid::FromName("RoamingNpc");

    // Fault injection: first load attempt throws an exception -> MUST recover to Unloaded and succeed on retry!
    Scene->GetStreamingBridge()->SetCellLoader(
        [ChestGuid, NpcGuid, &LoadAttempts](const FCellKey& Key, const FCellDescriptor&, FCellLoadedPayload& Out) -> bool
        {
            const int Attempt = LoadAttempts.fetch_add(1, std::memory_order_acq_rel);
            if (Attempt == 0)
            {
                throw std::runtime_error("Simulated I/O failure on attempt 0");
            }
            Out.Key = Key;
            std::vector<FProjectCellBlueprint> Bps;

            FProjectCellBlueprint Chest{};
            Chest.Guid             = ChestGuid;
            Chest.bCellScoped      = true;
            Chest.Transform        = FTransform3D{ { 200010.0, 2.0, 20.0 }, FQuat::Identity(), { 1, 1, 1 } };
            Chest.LocalHalfExtents = { 1.0f, 1.0f, 1.0f };
            Chest.InitialStateWord = 0x10;
            Bps.push_back(Chest);

            FProjectCellBlueprint Npc{};
            Npc.Guid             = NpcGuid;
            Npc.bCellScoped      = true;
            Npc.Transform        = FTransform3D{ { 200015.0, 2.0, 25.0 }, FQuat::Identity(), { 1, 1, 1 } };
            Npc.LocalHalfExtents = { 0.5f, 1.0f, 0.5f };
            Bps.push_back(Npc);

            Out.UserData = std::move(Bps);
            return true;
        });

    Scene->GetStreamingBridge()->SetCellMaterializer(
        [Scene, &SavedDeltas](const FCellKey& Key, FChunkGroupId GroupId, IECSRegistry& Reg, const FCellLoadedPayload& Payload)
        {
            const auto* Bps = std::any_cast<std::vector<FProjectCellBlueprint>>(&Payload.UserData);
            if (Bps == nullptr) { return false; }
            const auto DeltaIt = SavedDeltas.find(Key);
            for (const FProjectCellBlueprint& Bp : *Bps)
            {
                if (Bp.Guid.IsValid() && Scene->FindEntityByGuid(Bp.Guid).IsValid())
                {
                    continue; // Already alive (e.g., promoted to GlobalRoaming).
                }
                FTransform3D Xform  = Bp.Transform;
                std::uint64_t State = Bp.InitialStateWord;
                bool bRestored      = false;
                if (DeltaIt != SavedDeltas.end() && Bp.bCellScoped)
                {
                    for (const FProjectEntityDelta& Ed : DeltaIt->second)
                    {
                        if (Ed.Guid == Bp.Guid)
                        {
                            State          = Ed.StateWord;
                            Xform.Position = Ed.Position;
                            bRestored      = true;
                            break;
                        }
                    }
                }
                const FEntity E = Scene->SpawnNode(Bp.Guid, Xform, Bp.LocalHalfExtents, GroupId);
                if (!E.IsValid() || !Reg.AddComponent(E, FProjectStreamRole{ Bp.bCellScoped, bRestored, State }))
                    return false;
            }
            return true;
        });

    Scene->GetStreamingBridge()->SetCellBeforeUnloadCallback(
        [&SavedDeltas](const FCellKey& Key, FChunkGroupId GroupId, IECSRegistry& Reg)
        {
            std::vector<FProjectEntityDelta> List;
            const IECSRegistry& ConstReg = Reg;
            ConstReg.Query()
                .WithPartitionGroup(GroupId)
                .WithInactive(true)
                .ForEach([&](FEntity E, const FEntityGuidComponent& G, const FProjectStreamRole& Role)
                {
                    if (!Role.bCellScoped || !Role.bDirty || !G.Guid.IsValid()) { return; }
                    FProjectEntityDelta Ed{};
                    Ed.Guid      = G.Guid;
                    Ed.StateWord = Role.StateWord;
                    if (const auto* W = ConstReg.GetComponentConst<FWorldTransform3DComponent>(E))
                    {
                        Ed.Position = W->Absolute.Position;
                    }
                    List.push_back(Ed);
                });
            if (!List.empty())
            {
                SavedDeltas[Key] = std::move(List);
            }
        });

    FStreamingSourceDesc Player{};
    Player.Name      = "Hero";
    Player.Location  = { 200000.0, 2.0, 20.0 };
    Player.bActivate = true;

    FGameplayFrameParams Params{};
    Params.FocusWorldPos    = Player.Location;
    Scene->GetPartition()->SetStreamingSources({ &Player, 1 });
    Params.Tasks            = &Tasks;

    // Frame 10: LWC rebases to ~200 km + triggers attempt 0 (which throws).
    Params.FrameNumber = 10;
    Tasks.Advance(10);
    CHECK(OpenWorld.Tick(Params) == EGameplayTickResult::Success);
    Scene->GetStreamingBridge()->FlushAsyncCellLoads();
    CHECK(Scene->GetOriginTracker().GetState().RebaseCount >= 1u);
    CHECK(Scene->GetPartition()->GetCellState(FarKey) == ECellStateType::Unloaded); // Recovered!

    // Frame 11 + Flush + Frame 12: Attempt 1 succeeds -> materializes & activates FarCell.
    Params.FrameNumber = 11;
    Tasks.Advance(11);
    CHECK(OpenWorld.Tick(Params) == EGameplayTickResult::Success);
    Scene->GetStreamingBridge()->FlushAsyncCellLoads();
    CHECK(Scene->GetPartition()->GetCellState(FarKey) == ECellStateType::Loaded);

    Params.FrameNumber = 12;
    Tasks.Advance(12);
    CHECK(OpenWorld.Tick(Params) == EGameplayTickResult::Success);
    CHECK(Scene->GetPartition()->GetCellState(FarKey) == ECellStateType::Activated);

    const FEntity ChestE = Scene->FindEntityByGuid(ChestGuid);
    const FEntity NpcE   = Scene->FindEntityByGuid(NpcGuid);
    CHECK(ChestE.IsValid() && NpcE.IsValid());

    // Mark Chest dirty (opened) and promote NPC to GlobalRoaming.
    if (auto* R = OpenWorld.GetRegistry().GetComponent<FProjectStreamRole>(ChestE))
    {
        R->StateWord = 0xCAFEu;
        R->bDirty    = true;
    }
    if (auto* R = OpenWorld.GetRegistry().GetComponent<FProjectStreamRole>(NpcE))
    {
        R->bCellScoped = false;
    }
    CHECK(Scene->GetStreamingBridge()->PromoteToGlobalGroup(NpcE));

    // Verify D2 relative coordinate precision at 200 km + Frustum extraction via SpatialAccel -> Scene!
    const auto* ChestW = OpenWorld.GetRegistry().GetComponentConst<FWorldTransform3DComponent>(ChestE);
    CHECK(ChestW != nullptr && std::abs(ChestW->RelativePosition.X) < 512.0f);

    const FMat4 View = FMat4::LookAt(ChestW->RelativePosition + FVec3{ 0, 0, 10.0f },
        ChestW->RelativePosition, { 0, 1, 0 });
    const FMat4 Proj = FMat4::Perspective(KPi * 0.5f, 1.0f, 0.5f, 100.0f, EClipDepthRangeType::ReverseZeroToOne);
    std::vector<std::uint64_t> RawHits;
    Scene->GetSpatialIndex()->QueryFrustum(
        FFrustum::FromViewProjection(Proj * View, EClipDepthRangeType::ReverseZeroToOne), RawHits);
    std::vector<FEntity> Candidates;
    for (const std::uint64_t P : RawHits) { Candidates.push_back(FEntity::Unpack(P)); }
    std::vector<FSceneSnapshotItem> Vis;
    Scene->ExtractSnapshotForEntities(Candidates, Vis);
    CHECK(!Vis.empty());

    // Teleport away to unload FarCell: Chest saves delta & unloads, NPC survives!
    Player.Location      = { 0.0, 2.0, 0.0 };
    Params.FocusWorldPos = Player.Location;
    Scene->GetPartition()->SetStreamingSources({ &Player, 1 });
    Params.FrameNumber   = 13;
    Tasks.Advance(13);
    CHECK(OpenWorld.Tick(Params) == EGameplayTickResult::Success);
    CHECK(Scene->GetPartition()->GetCellState(FarKey) == ECellStateType::Unloaded);
    CHECK(!Scene->FindEntityByGuid(ChestGuid).IsValid());
    CHECK(Scene->FindEntityByGuid(NpcGuid).IsValid()); // Survived!
    CHECK(Scene->GetStats().TrackedGuidCount == 1 && Scene->GetSpatialIndex()->GetStats().LiveCount == 1);
    CHECK(SavedDeltas.size() == 1u);

    // Return to 200 km: Chest restores StateWord == 0xCAFEu, NPC is NOT duplicated!
    Player.Location      = { 200000.0, 2.0, 20.0 };
    Params.FocusWorldPos = Player.Location;
    Scene->GetPartition()->SetStreamingSources({ &Player, 1 });
    Params.FrameNumber   = 14;
    Tasks.Advance(14);
    CHECK(OpenWorld.Tick(Params) == EGameplayTickResult::Success);
    Scene->GetStreamingBridge()->FlushAsyncCellLoads();
    Params.FrameNumber = 15;
    Tasks.Advance(15);
    CHECK(OpenWorld.Tick(Params) == EGameplayTickResult::Success);

    const FEntity ReloadedChest = Scene->FindEntityByGuid(ChestGuid);
    CHECK(ReloadedChest.IsValid() && ReloadedChest != ChestE);
    CHECK(Scene->FindEntityByGuid(NpcGuid) == NpcE);
    CHECK(Scene->GetStats().TrackedGuidCount == 2 && Scene->GetSpatialIndex()->GetStats().LiveCount == 2);
    const auto* Role = OpenWorld.GetRegistry().GetComponentConst<FProjectStreamRole>(ReloadedChest);
    CHECK(Role != nullptr && Role->StateWord == 0xCAFEu);

    OpenWorld.Shutdown();
    return true;
}

Maho::FCellDescriptor AlwaysLoadedCell(std::int64_t X)
{
    Maho::FCellDescriptor Cell;
    Cell.Key.CoordX = X;
    Cell.LoadType = Maho::ECellLoadType::AlwaysLoaded;
    return Cell;
}

bool TestStreamingReattach()
{
    using namespace Maho;
    auto Partitions = GetWorldPartitionFactory();
    auto Registries = GetService<IECSRegistryFactory>();
    CHECK(Partitions && Registries);
    auto* Session = Partitions->CreateSession("Reattach");
    auto* Registry = Registries->CreateRegistry("Reattach");
    const auto Cell = AlwaysLoadedCell(0);
    CHECK(Session && Registry && Session->RegisterGrid({"Standalone"}) && Session->RegisterCell(Cell));
    auto Active = [&] { return Session->GetCellState(Cell.Key) == ECellStateType::Activated; };
    auto Spawn = [](const FCellKey&, FChunkGroupId Group, IECSRegistry& R, const FCellLoadedPayload&)
    {
        return R.CreateEntityInPartition(Group, FPositionComp{}).IsValid();
    };
    (void)Session->UpdateStreaming(0, 0, 0);
    (void)Session->UpdateStreaming(0, 0, 0);
    CHECK(Active()); // No materialization until a bridge is installed.
    FPartitionStreamingBridge A, B;
    auto Attach = [&](FPartitionStreamingBridge& Bridge)
    {
        if (!Bridge.Initialize(*Registry, *Session, false)) { return false; }
        Bridge.SetCellMaterializer(Spawn);
        if (Active() || Session->GetCellLoadGeneration(Cell.Key)) { return false; }
        Bridge.UpdateStreaming(0, 0, 0);
        Bridge.UpdateStreaming(0, 0, 0);
        return Active() && Registry->GetEntityCount() == 1;
    };
    CHECK(Attach(A));
    const auto First = Session->GetCellLoadGeneration(Cell.Key);
    Session->SetActivationSink(&A);
    CHECK(Active() && Session->GetCellLoadGeneration(Cell.Key) == First);
    A.Shutdown();
    CHECK(!Active() && !Registry->GetEntityCount() && !Session->GetCellLoadGeneration(Cell.Key));
    CHECK(Attach(A) && Session->GetCellLoadGeneration(Cell.Key) > First);

    // Displace A while one live group and one undelivered payload belong to it.
    const auto Extra = AlwaysLoadedCell(1);
    CHECK(Session->RegisterCell(Extra));
    (void)Session->UpdateStreaming(0, 0, 0);
    const auto Pending = Session->GetCellLoadGeneration(Extra.Key);
    CHECK(Pending && A.GetCompletionStats().Outstanding == 1);
    CHECK(B.Initialize(*Registry, *Session, false));
    CHECK(!Registry->GetEntityCount() && !A.CanRequestLoad() && !A.Initialize(*Registry, *Session, false));
    B.SetCellMaterializer(Spawn);
    (void)Session->UpdateStreaming(0, 0, 0);
    CHECK(!Session->NotifyCellLoaded(Extra.Key, Pending) && !Session->NotifyCellLoadFailed(Extra.Key, Pending));
    CHECK(!A.PumpAsyncCellLoads());
    A.Shutdown();
    CHECK(B.PumpAsyncCellLoads() == 2);
    B.UpdateStreaming(0, 0, 0);
    CHECK(Active() && Registry->GetEntityCount() == 2);

    // A failing unload hook must not strand subsequent groups or the session.
    B.SetCellBeforeUnloadCallback([](const FCellKey&, FChunkGroupId, IECSRegistry&)
    {
        throw std::runtime_error("Injected unload failure");
    });
    CHECK(A.Initialize(*Registry, *Session, false));
    CHECK(!Registry->GetEntityCount() && !B.CanRequestLoad());
    A.SetCellMaterializer(Spawn);
    A.UpdateStreaming(0, 0, 0);
    A.UpdateStreaming(0, 0, 0);
    CHECK(Active() && Registry->GetEntityCount() == 2);
    CHECK(Partitions->DestroySession(Session));
    CHECK(!Registry->GetEntityCount() && !A.CanRequestLoad());
    CHECK(Registries->DestroyRegistry(Registry));
    A.Shutdown();
    B.Shutdown();
    return true;
}

bool TestStreamingBackpressure()
{
    using namespace Maho;
    using Clock = std::chrono::steady_clock;
    constexpr std::size_t Count = 384, Cap = 12, PerTick = 3;
    std::vector<std::int64_t> Delivered;
    std::vector<double> Micros;
    Delivered.reserve(Count + 1);
    TGameplayFramework<ESpaceDimType::Space3D> World;
    FSceneFeatureDesc Desc{};
    Desc.bWorldPartition = true;
    Desc.MaxLoadsPerFrame = Desc.MaxActivationsPerFrame = 0;
    Desc.CompletionBudget = {PerTick, 0, Cap};
    auto* Scene = World.AddFeature<TSceneFeature<ESpaceDimType::Space3D>>(Desc);
    CHECK(Scene && World.Initialize());
    auto& Partition = *Scene->GetPartition();
    auto& Bridge = *Scene->GetStreamingBridge();
    CHECK(Partition.RegisterGrid({"Burst"}));
    for (std::size_t I = 0; I < Count; ++I) { CHECK(Partition.RegisterCell(AlwaysLoadedCell(I))); }
    Bridge.SetCellMaterializer([&](const FCellKey& Key, FChunkGroupId, IECSRegistry&, const FCellLoadedPayload&)
    {
        Delivered.push_back(Key.CoordX);
        return true;
    });
    std::uint64_t Wait = 0;
    std::size_t PeakOutstanding = 0;
    for (std::size_t I = 0; I * PerTick < Count + 1; ++I)
    {
        // Later arrivals cannot jump the driver batch, even if their key sorts first.
        if (I == 1) { CHECK(Partition.RegisterCell(AlwaysLoadedCell(-1))); }
        const auto Start = Clock::now();
        CHECK(World.Tick({}) == EGameplayTickResult::Success);
        Micros.push_back(std::chrono::duration<double, std::micro>(Clock::now() - Start).count());
        const auto S = Bridge.GetCompletionStats();
        Wait = std::max(Wait, S.MaxWaitTicks);
        PeakOutstanding = std::max(PeakOutstanding, S.PeakOutstanding);
        CHECK(S.Materialized == std::min(PerTick, Count + 1 - I * PerTick));
        CHECK(S.CostUsed == S.Retired && S.Retired == S.Materialized && !S.Oversized);
        CHECK(S.Outstanding <= Cap && !S.Stale && !S.Failed);
        const auto P = Partition.GetStats();
        CHECK(!P.LastLoadFailureCount && P.LoadingCount == S.Outstanding);
        if (!I) { CHECK(P.PendingCount == Count - Cap && S.Outstanding == Cap - PerTick); }
    }
    CHECK(Wait > 0 && Wait <= 2 * Cap / PerTick && PeakOutstanding == Cap);
    CHECK(Delivered.size() == Count + 1 && Bridge.GetCompletionStats().Outstanding == 0);
    for (std::size_t I = 0; I < Cap; ++I) { CHECK(Delivered[I] == static_cast<std::int64_t>(I)); }
    std::sort(Delivered.begin(), Delivered.end());
    for (std::size_t I = 0; I <= Count; ++I) { CHECK(Delivered[I] == static_cast<std::int64_t>(I) - 1); }
    CHECK(World.Tick({}) == EGameplayTickResult::Success);
    CHECK(Partition.GetStats().ActivatedCount == Count + 1 && !Bridge.GetCompletionStats().Retired);
    std::sort(Micros.begin(), Micros.end());
    std::printf("streaming_budget cells=%zu ticks=%zu max_outstanding=%zu cap=%zu max_wait=%llu p50_us=%.3f p99_us=%.3f peak_us=%.3f\n",
        Count + 1, Micros.size(), PeakOutstanding, PerTick, static_cast<unsigned long long>(Wait),
        Micros[Micros.size() / 2], Micros[99 * Micros.size() / 100], Micros.back());
    return true;
}

bool TestStreamingCompletionCosts()
{
    using namespace Maho;
    std::vector<std::int64_t> Delivered;
    TGameplayFramework<ESpaceDimType::Space3D> World;
    FSceneFeatureDesc Desc{};
    Desc.bWorldPartition = true;
    Desc.CompletionBudget = {3, 3, 10};
    auto* Scene = World.AddFeature<TSceneFeature<ESpaceDimType::Space3D>>(Desc);
    CHECK(Scene && World.Initialize());
    auto& Partition = *Scene->GetPartition();
    auto& Bridge = *Scene->GetStreamingBridge();
    CHECK(Partition.RegisterGrid({"Costs"}));
    for (int I = 0; I < 9; ++I) { CHECK(Partition.RegisterCell(AlwaysLoadedCell(I))); }
    auto WaitForLoader = [&]()
    {
        using Clock = std::chrono::steady_clock;
        const auto End = Clock::now() + std::chrono::seconds(5);
        while (Bridge.GetPendingAsyncLoadCount() && Clock::now() < End) { std::this_thread::yield(); }
        return !Bridge.GetPendingAsyncLoadCount();
    };
    Bridge.SetCellLoader([](const FCellKey& Key, const FCellDescriptor&, FCellLoadedPayload& Payload)
    {
        Payload.MaterializationCost = Key.CoordX < 2 ? 2 : Key.CoordX == 2 ? 5 : 0;
        return Key.CoordX != 5;
    });
    Bridge.SetCellMaterializer([&](const FCellKey& Key, FChunkGroupId, IECSRegistry&, const FCellLoadedPayload&)
    {
        Delivered.push_back(Key.CoordX);
        return true;
    });
    (void)Partition.UpdateStreaming(0, 0, 0);
    CHECK(WaitForLoader() && Bridge.GetCompletionStats().Outstanding == 9);
    CHECK(Bridge.PumpAsyncCellLoads() == 1 && Bridge.GetCompletionStats().CostUsed == 2);
    const auto Reload = AlwaysLoadedCell(4);
    const auto Generation = Partition.GetCellLoadGeneration(Reload.Key);
    CHECK(Partition.UnregisterCell(Reload.Key) && Partition.RegisterCell(Reload));
    (void)Partition.UpdateStreaming(0, 0, 0);
    CHECK(WaitForLoader() && Partition.GetCellLoadGeneration(Reload.Key) != Generation);
    CHECK(Bridge.PumpAsyncCellLoads() == 1 && Bridge.GetCompletionStats().CostUsed == 2);
    CHECK(Bridge.PumpAsyncCellLoads() == 1 && Bridge.GetCompletionStats().Oversized);
    CHECK(Bridge.GetCompletionStats().CostUsed == 5 && Delivered.back() == 2);
    CHECK(Bridge.PumpAsyncCellLoads() == 1 && Delivered.back() == 3);
    const auto Mixed = Bridge.GetCompletionStats();
    CHECK(Mixed.Retired == 3 && Mixed.Stale == 1 && Mixed.Failed == 1 && Mixed.CostUsed == 1);
    CHECK(Partition.GetCellState(Reload.Key) == ECellStateType::Loading);
    CHECK(Partition.GetCellState(AlwaysLoadedCell(5).Key) == ECellStateType::Unloaded);
    Bridge.FlushAsyncCellLoads();
    CHECK(Bridge.GetCompletionStats().Materialized == 4 && !Bridge.GetCompletionStats().Outstanding);
    CHECK((Delivered == std::vector<std::int64_t>{0, 1, 2, 3, 6, 7, 8, 4}));

    // Retain payloads in both the driver batch and mailbox. Teardown must release
    // their captures without ever applying a pending load to the ECS.
    Partition.ClearCells();
    for (int I = 0; I < 5; ++I) { CHECK(Partition.RegisterCell(AlwaysLoadedCell(I))); }
    auto Token = std::make_shared<int>(42);
    std::weak_ptr<int> Held = Token;
    Bridge.SetCellLoader([Keep = std::move(Token)](const FCellKey&, const FCellDescriptor&, FCellLoadedPayload& Payload)
    {
        Payload.UserData = Keep;
        return true;
    });
    (void)Partition.UpdateStreaming(0, 0, 0);
    CHECK(WaitForLoader() && Bridge.PumpAsyncCellLoads() == 3);
    CHECK(Partition.RegisterCell(AlwaysLoadedCell(10)));
    (void)Partition.UpdateStreaming(0, 0, 0);
    CHECK(WaitForLoader() && Bridge.GetCompletionStats().Outstanding == 3);
    Bridge.SetCellLoader({});
    Bridge.BeginStop();
    CHECK(!Held.expired() && !Bridge.CanRequestLoad() && !Bridge.PumpAsyncCellLoads());
    World.Shutdown();
    CHECK(Held.expired() && Delivered.size() == 11);
    return true;
}

class FGameplayWorldTestApp final : public Maho::FEngineBase
{
protected:
    int OnRun() override
    {
        if (!TestEcsV2(TaskSystem(), WorkerPool()))   { return 1; }
        if (!TestSceneFeature(TaskSystem()))          { return 1; }
        if (!TestOriginJoin(TaskSystem()))            { return 1; }
        if (!TestSceneReattach())                     { return 1; }
        if (!TestSceneWithoutSpatialIndex())          { return 1; }
        if (!TestSpatialAccelV2())                    { return 1; }
        if (!TestWorldPartitionV2())                  { return 1; }
        if (!TestStreamingReattach())                 { return 1; }
        if (!TestStreamingBackpressure())              { return 1; }
        if (!TestStreamingCompletionCosts())           { return 1; }
        if (!TestSpatialLeaseV2())                    { return 1; }
        if (!TestOpenWorldFrameworkE2E(TaskSystem())) { return 1; }

        std::printf("MahoGameplayWorldTests (v2): ALL PASSED\n");
        return 0;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FGameplayWorldTestApp)
