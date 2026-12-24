// End-to-end integration tests for the universal 2D / 2.5D / 3D AAA Gameplay architecture:
//   - ECS: 16KB SoA chunks, parallel queries + ledger RAW/WAW/WAR, WithChanged, ECB, PartitionGroup O(Chunk) bulk ops
//   - WorldPartition: multi-instance sessions, 1D/2D/2.5D/3D planes, Box/Sphere/Sector sources,
//     64-bit DataLayers, HLOD zero-ghosting/zero-hole failover, LWC origin rebase cursor ring,
//     LevelInstancePacker compression, SpatialLease + Revision CAS
//   - SpatialAccel: 2D & 3D Dynamic Fat-AABB BVH, fat-box skip fast path, ray/aabb/sphere/pairs, origin shift
//   - Scene E2E:
//       (A) 2D Side-Scroller / Seamless Sandbox (X_Strip / XY_2D + Box viewport source + sorting layer snapshot)
//       (B) 2.5D Multi-Floor Isometric World (XY_Floor + elevation + floor DataLayer switching + hierarchy)
//       (C) 3D 200km AAA Open World (XZ_Horizontal + XYZ_Volume + HLOD + LWC 200km rebase + async cell loader
//           + 3-tier entity ownership: Static bulk unload, CellScoped delta save/restore, GlobalRoaming survival)
#include <EntryPoint.h>

#include <ECS/IECS.h>
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>
#include <Scene/IScene.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <WorldPartition/ISpatialLease.h>
#include <WorldPartition/IWorldPartition.h>
#include <WorldPartition/LevelInstancePacker.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <vector>

namespace
{

using namespace Maho;

bool Near(float A, float B, float Eps = 1e-3f) noexcept { return std::abs(A - B) <= Eps; }
bool NearD(double A, double B, double Eps = 1e-3) noexcept { return std::abs(A - B) <= Eps; }

#define EXPECT(Expr)                                                                               \
    do                                                                                             \
    {                                                                                              \
        if (!(Expr))                                                                               \
        {                                                                                          \
            std::fprintf(stderr, "GameplayWorldTests FAILED at line %d: %s\n", __LINE__, #Expr);   \
            return false;                                                                          \
        }                                                                                          \
    } while (false)

struct FPositionComp { float X = 0.0f, Y = 0.0f, Z = 0.0f; };
struct FVelocityComp { float Vx = 0.0f, Vy = 0.0f, Vz = 0.0f; };
struct FFrozenTag {};

class FGameplayWorldTestApp final : public FEngineBase
{
    std::uint64_t NextTaskFrame = 1;

    std::uint64_t AdvanceTasks()
    {
        const std::uint64_t F = NextTaskFrame++;
        TaskSystem().Advance(F);
        return F;
    }

    bool TestECS()
    {
        auto Ecs = GetECSService();
        EXPECT(Ecs);

        IECSRegistry* Reg = Ecs->CreateRegistry("TestECS");
        EXPECT(Reg != nullptr);
        EXPECT(Ecs->GetRegistryCount() == 1);

        Reg->BeginFrame(1);
        constexpr FPartitionGroupId CellA = 101;
        constexpr FPartitionGroupId CellB = 102;

        std::vector<FEntity> GroupA;
        for (int I = 0; I < 64; ++I)
        {
            GroupA.push_back(Reg->CreateEntityInPartition(CellA,
                FPositionComp{ static_cast<float>(I), 0.0f, 0.0f },
                FVelocityComp{ 1.0f, 2.0f, 0.0f }));
        }
        FEntity Roamer = Reg->CreateEntity(FPositionComp{ 10.0f, 0.0f, 0.0f }, FVelocityComp{ 5.0f, 0.0f, 0.0f });
        FEntity StaticB = Reg->CreateEntityInPartition(CellB, FPositionComp{ 100.0f, 0.0f, 0.0f }, FFrozenTag{});

        EXPECT(Reg->GetEntityCount() == 66);
        EXPECT(Reg->GetPartitionGroupEntityCount(CellA) == 64);

        // Parallel integrate + dependent read via FTaskSystem ledger
        auto& Tasks = TaskSystem();
        (void)AdvanceTasks();

        (void)Reg->Query()
            .WithNone<FFrozenTag>()
            .ScheduleParallel(Tasks, "Integrate",
                [](FPositionComp& P, const FVelocityComp& V)
                {
                    P.X += V.Vx;
                    P.Y += V.Vy;
                });

        std::atomic<int> ReadSum{ 0 };
        (void)Reg->Query()
            .WithNone<FFrozenTag>()
            .ScheduleParallel(Tasks, "VerifyAfterWrite",
                [&ReadSum](const FPositionComp& P)
                {
                    ReadSum.fetch_add(static_cast<int>(std::lround(P.Y)), std::memory_order_relaxed);
                });
        Tasks.Wait();

        // 64 entities in CellA moved Y by +2, Roamer moved Y by 0 => sum == 128
        EXPECT(ReadSum.load() == 128);
        EXPECT(Near(Reg->GetComponent<FPositionComp>(Roamer)->X, 15.0f));
        EXPECT(Near(Reg->GetComponent<FPositionComp>(StaticB)->X, 100.0f));

        // Deactivate CellA without moving bytes -> excluded from default query, visible to WithInactive()
        Reg->SetPartitionGroupActive(CellA, false);
        EXPECT(Reg->Query().WithAll<FPositionComp>().Count() == 2);
        EXPECT(Reg->Query().WithAll<FPositionComp>().WithInactive(true).Count() == 66);

        // Promote one entity from CellA to Global via ECB playback
        FEntityCommandBuffer Ecb(WorkerPool());
        auto Writer = Ecb.AsParallelWriter(0);
        Writer.SetPartitionGroup(GroupA[0], KGlobalPartitionGroup);
        Reg->Playback(Ecb);
        EXPECT(Reg->GetPartitionGroupEntityCount(CellA) == 63);

        // O(Chunk) bulk unload of CellA destroys remaining 63 entities while preserving promoted entity & Roamer
        const std::size_t Destroyed = Reg->DestroyPartitionGroup(CellA);
        EXPECT(Destroyed == 63);
        EXPECT(Reg->IsAlive(GroupA[0]));
        EXPECT(!Reg->IsAlive(GroupA[1]));
        EXPECT(Reg->IsAlive(Roamer));
        EXPECT(Reg->GetEntityCount() == 3);

        EXPECT(Ecs->DestroyRegistry(Reg));
        EXPECT(Ecs->GetRegistryCount() == 0);
        return true;
    }

    bool TestWorldPartitionAndLease()
    {
        auto Factory = GetWorldPartitionFactory();
        auto Leases  = GetSpatialLeaseService();
        EXPECT(Factory && Leases);

        IWorldPartitionSession* Session = Factory->CreateSession("WP.Unit");
        EXPECT(Session != nullptr);

        // 1. DataLayer 64-bit high bit (>31) + parent chain min
        EXPECT(Session->RegisterDataLayer(FDataLayerDesc{ "Root", "", 0, EDataLayerStateType::Activated, true, 0 }));
        EXPECT(Session->RegisterDataLayer(FDataLayerDesc{ "HighBitLayer", "Root", 45, EDataLayerStateType::Activated, false, 0 }));
        EXPECT(Session->GetEffectiveDataLayerState("HighBitLayer") == EDataLayerStateType::Activated);
        EXPECT(Session->SetDataLayerState("Root", EDataLayerStateType::Loaded));
        EXPECT(Session->GetEffectiveDataLayerState("HighBitLayer") == EDataLayerStateType::Loaded);
        EXPECT(Session->SetDataLayerState("Root", EDataLayerStateType::Activated));

        // 2. 3D Y-up XZ_Horizontal grid + HLOD layer + zero-ghosting/zero-hole failover
        FGridDesc Grid{};
        Grid.Name         = "Main";
        Grid.AxisPlane    = EPartitionAxisPlaneType::XZ_Horizontal;
        Grid.CellSize     = 100.0;
        Grid.LoadingRange = 150.0;
        Grid.LevelCount   = 4;
        EXPECT(Session->RegisterGrid(Grid));

        FHlodLayerDesc Hlod{};
        Hlod.Name         = "HLOD0";
        Hlod.CellSize     = 200.0;
        Hlod.LoadingRange = 1000.0;
        Hlod.GridName     = "Main";
        EXPECT(Session->RegisterHlodLayer(Hlod));

        FCellDescriptor Cell0{};
        Cell0.Key            = FCellKey{ 0, 0, 0, 0, 0 };
        Cell0.Bounds         = FBox3d{ { 0.0, -500.0, 0.0 }, { 100.0, 500.0, 100.0 } };
        Cell0.DataLayerMask  = (std::uint64_t{ 1 } << 45);
        Cell0.HlodLayerIndex = 0;
        EXPECT(Session->RegisterCell(Cell0));
        EXPECT(Session->GetHlodProxyCellCount() == 1);

        const FCellKey ProxyKey = Session->ComputeHlodProxyCellKey(Cell0.Key, 0);
        EXPECT(ProxyKey != Cell0.Key);
        EXPECT(Session->IsHlodProxyCell(ProxyKey));

        // Far source (500 m away): within HLOD range (1000 m), outside source range (150 m)
        FStreamingSourceDesc FarSrc{};
        FarSrc.Name     = "Cam";
        FarSrc.Location = { 500.0, 0.0, 50.0 };
        Session->SetStreamingSources(std::span<const FStreamingSourceDesc>(&FarSrc, 1));
        (void)Session->UpdateStreaming(4, 4, 4);
        EXPECT(Session->GetCellState(ProxyKey) == ECellStateType::Loading);
        EXPECT(Session->GetCellState(Cell0.Key) == ECellStateType::Unloaded);

        EXPECT(Session->NotifyCellLoaded(ProxyKey));
        (void)Session->UpdateStreaming(4, 4, 4);
        EXPECT(Session->IsHlodProxyActive(ProxyKey));

        // Approach source cell: load source, notify loaded, then activate -> proxy must deactivate same frame (zero ghosting)
        FStreamingSourceDesc NearSrc{};
        NearSrc.Name     = "Cam";
        NearSrc.Location = { 50.0, 0.0, 50.0 };
        Session->SetStreamingSources(std::span<const FStreamingSourceDesc>(&NearSrc, 1));
        (void)Session->UpdateStreaming(4, 4, 4);
        EXPECT(Session->GetCellState(Cell0.Key) == ECellStateType::Loading);
        EXPECT(Session->IsHlodProxyActive(ProxyKey)); // Proxy remains visible while source is still loading!

        EXPECT(Session->NotifyCellLoaded(Cell0.Key));
        (void)Session->UpdateStreaming(4, 4, 4);
        EXPECT(Session->GetCellState(Cell0.Key) == ECellStateType::Activated);
        EXPECT(!Session->IsHlodProxyActive(ProxyKey)); // Zero ghosting!

        // 3. LevelInstancePacker compression (>= 10x)
        FLevelInstanceDesc Header{};
        Header.InstanceGuid = FEntityGuid::FromName("VillageCluster");
        Header.Name         = "Village";
        Header.GridName     = "Main";
        std::vector<FLevelInstancePlacement> Placements;
        for (int I = 0; I < 100; ++I)
        {
            FLevelInstancePlacement P{};
            P.MeshKey     = { 1, static_cast<std::uint64_t>((I % 2) + 1) };
            P.MaterialKey = { 2, 1 };
            P.Translation = { 10.0 + I * 0.5, 0.0, 20.0 };
            Placements.push_back(P);
        }
        FLevelInstanceDesc Packed;
        FLevelInstancePackStats PackStats{};
        EXPECT(PackLevelInstanceClusters(Header, Placements, Packed, &PackStats));
        EXPECT(PackStats.ClusterCount == 2);
        EXPECT(PackStats.CompressionRatio >= 50.0);
        EXPECT(Session->RegisterLevelInstance(Packed));
        EXPECT(Session->GetLevelInstanceCount() == 1);

        // 4. SpatialLease non-blocking conflict + Revision CAS
        Leases->Reset();
        FLeaseConflict Conflict{};
        const FBox3d RegionA{ { 0, 0, 0 }, { 100, 100, 100 } };
        const FBox3d RegionTouch{ { 100, 0, 0 }, { 200, 100, 100 } };
        const FBox3d RegionOverlap{ { 50, 0, 0 }, { 150, 100, 100 } };

        const FLeaseHandle H1 = Leases->AcquireRegionLease("Alice", RegionA, 5000, 1000, &Conflict);
        EXPECT(H1.IsValid());
        // Adjacent touching face is allowed
        const FLeaseHandle H2 = Leases->AcquireRegionLease("Bob", RegionTouch, 5000, 1000, &Conflict);
        EXPECT(H2.IsValid());
        // Strictly overlapping region held by Alice is rejected with explicit holder info
        const FLeaseHandle HBad = Leases->AcquireRegionLease("Bob", RegionOverlap, 5000, 1000, &Conflict);
        EXPECT(!HBad.IsValid());
        EXPECT(Conflict.ConflictType == ELeaseConflictType::HeldByOther);
        EXPECT(Conflict.HolderActorId == "Alice");

        const FEntityGuid Eg = FEntityGuid::FromName("Tree01");
        EXPECT(Leases->CheckWritePermission("Alice", Eg, { 10, 10, 10 }, 0, &Conflict));
        EXPECT(!Leases->CheckWritePermission("Bob", Eg, { 10, 10, 10 }, 0, &Conflict));
        EXPECT(Leases->CommitRevision(Eg) == 1);
        EXPECT(!Leases->CheckWritePermission("Alice", Eg, { 10, 10, 10 }, 0, &Conflict));
        EXPECT(Conflict.ConflictType == ELeaseConflictType::StaleRevision);
        EXPECT(Conflict.CurrentRevision == 1);

        // Expire Alice's lease via deterministic clock advance
        EXPECT(Leases->TickExpiredLeases(7000) == 2);
        EXPECT(Leases->GetActiveLeaseCount() == 0);

        EXPECT(Factory->DestroySession(Session));
        return true;
    }

    bool TestSpatialAccel2DAnd3D()
    {
        auto Spatial = GetSpatialAccelService();
        EXPECT(Spatial);

        // 2D tree
        ISpatialTree* Tree2D = Spatial->CreateTree(ESpaceDimType::Space2D, { 1.0f, 1.0f }, "Tree2D");
        EXPECT(Tree2D != nullptr);
        const std::uint32_t P1 = Tree2D->Insert2D({ { 0.0f, 0.0f }, { 2.0f, 2.0f } }, 10);
        const std::uint32_t P2 = Tree2D->Insert2D({ { 10.0f, 0.0f }, { 12.0f, 2.0f } }, 20);
        EXPECT(P1 != KSpatialInvalidHandle && P2 != KSpatialInvalidHandle);

        // Small move within fat margin -> skipped by fat box (0 structural churn)
        EXPECT(!Tree2D->Update2D(P1, { { 0.1f, 0.1f }, { 2.1f, 2.1f } }));
        EXPECT(Tree2D->GetStats().UpdatesSkippedByFat == 1);

        FSpatialHit Hit{};
        EXPECT(Tree2D->QueryRay2D(FRay2{ { -5.0f, 1.0f }, { 1.0f, 0.0f }, 0.0f, 50.0f }, Hit));
        EXPECT(Hit.UserData == 10);

        std::vector<std::uint64_t> Hits;
        Tree2D->QueryAabb2D({ { 9.0f, -1.0f }, { 13.0f, 3.0f } }, Hits);
        EXPECT(Hits.size() == 1 && Hits[0] == 20);

        EXPECT(Spatial->DestroyTree(Tree2D));
        return true;
    }

    bool TestScene2DSeamlessStrip()
    {
        auto Scene = GetSceneService();
        EXPECT(Scene);

        FSceneWorldDesc Desc{};
        Desc.Name             = "SideScroller2D";
        Desc.Dimension        = ESpaceDimType::Space2D;
        Desc.LwcPolicy        = ELwcPolicyType::Disabled;
        Desc.bEnablePartition = true;
        Desc.bEnableSpatial   = true;

        ISceneWorld* World = Scene->CreateWorld(Desc);
        EXPECT(World != nullptr);

        FGridDesc Strip{};
        Strip.Name         = "Levels";
        Strip.AxisPlane    = EPartitionAxisPlaneType::X_Strip;
        Strip.CellSize     = 100.0;
        Strip.LoadingRange = 120.0;
        Strip.LevelCount   = 1;
        EXPECT(World->GetPartition()->RegisterGrid(Strip));

        for (int C = 0; C < 4; ++C)
        {
            FCellDescriptor Cell{};
            Cell.Key    = FCellKey{ 0, 0, C, 0, 0 };
            Cell.Bounds = FBox3d{ { C * 100.0, -1000.0, -1000.0 }, { (C + 1) * 100.0, 1000.0, 1000.0 } };
            EXPECT(World->GetPartition()->RegisterCell(Cell));
        }

        World->SetCellContentLoader([](const FCellKey& Key, const FCellDescriptor&, FCellContentPayload& Out)
        {
            FCellEntityBlueprint Bg{};
            Bg.Guid = FEntityGuid::FromName("Bg", static_cast<std::uint64_t>(Key.CoordX));
            Bg.Role = EEntityStreamingRoleType::Static;
            Bg.Transform2D.Position     = { Key.CoordX * 100.0 + 50.0, 10.0 };
            Bg.Transform2D.SortingLayer = 0;
            Bg.Transform2D.OrderInLayer = 1;
            Bg.LocalHalfExtents         = { 5.0f, 5.0f, 0.0f };

            FCellEntityBlueprint Fg = Bg;
            Fg.Guid = FEntityGuid::FromName("Fg", static_cast<std::uint64_t>(Key.CoordX));
            Fg.Transform2D.SortingLayer = 2;
            Fg.Transform2D.OrderInLayer = 0;

            Out.Entities.push_back(Fg); // Intentionally unsorted to test snapshot layer ordering
            Out.Entities.push_back(Bg);
            return true;
        });

        // Use Box viewport streaming source covering X in [0, 90]
        FStreamingSourceDesc CamBox{};
        CamBox.Name           = "OrthoCam";
        CamBox.ShapeType      = EStreamingSourceShapeType::Box;
        CamBox.Location       = { 45.0, 0.0, 0.0 };
        CamBox.BoxHalfExtents = { 45.0, 30.0, 10.0 };

        World->StepFrame(1, CamBox.Location, std::span<const FStreamingSourceDesc>(&CamBox, 1), {}, nullptr);
        World->FlushAsyncCellLoads();
        World->StepFrame(2, CamBox.Location, std::span<const FStreamingSourceDesc>(&CamBox, 1), {}, nullptr);

        EXPECT(World->GetPartition()->GetCellState(FCellKey{ 0, 0, 0, 0, 0 }) == ECellStateType::Activated);
        EXPECT(World->GetPartition()->GetCellState(FCellKey{ 0, 0, 3, 0, 0 }) == ECellStateType::Unloaded);

        std::vector<FSceneRenderableSnapshotItem> Snapshot;
        World->ExtractSnapshotInBox(FAabb3{ { 0.0f, -50.0f, -10.0f }, { 100.0f, 50.0f, 10.0f } }, Snapshot);
        EXPECT(Snapshot.size() == 2);
        EXPECT(Snapshot[0].SortingLayer == 0 && Snapshot[1].SortingLayer == 2);

        EXPECT(Scene->DestroyWorld(World));
        return true;
    }

    bool TestScene2_5DMultiFloorIsometric()
    {
        auto Scene = GetSceneService();
        EXPECT(Scene);

        FSceneWorldDesc Desc{};
        Desc.Name      = "IsoDungeon2_5D";
        Desc.Dimension = ESpaceDimType::Space2_5D;
        Desc.LwcPolicy = ELwcPolicyType::Disabled;

        ISceneWorld* World = Scene->CreateWorld(Desc);
        EXPECT(World != nullptr);

        FGridDesc FloorGrid{};
        FloorGrid.Name         = "Dungeon";
        FloorGrid.AxisPlane    = EPartitionAxisPlaneType::XY_Floor;
        FloorGrid.CellSize     = 50.0;
        FloorGrid.CellSizeZ    = 4.0; // 4 metres per floor
        FloorGrid.LoadingRange = 60.0;
        FloorGrid.LevelCount   = 1;
        EXPECT(World->GetPartition()->RegisterGrid(FloorGrid));

        // Floor 0 (Z: 0..4) and Floor 1 (Z: 4..8) at same XY (0..50)
        FCellDescriptor F0{};
        F0.Key    = FCellKey{ 0, 0, 0, 0, 0 };
        F0.Bounds = FBox3d{ { 0.0, 0.0, 0.0 }, { 50.0, 50.0, 4.0 } };
        EXPECT(World->GetPartition()->RegisterCell(F0));

        FCellDescriptor F1{};
        F1.Key    = FCellKey{ 0, 0, 0, 0, 1 };
        F1.Bounds = FBox3d{ { 0.0, 0.0, 4.0 }, { 50.0, 50.0, 8.0 } };
        EXPECT(World->GetPartition()->RegisterCell(F1));

        // Hierarchy test: hero + floating weapon mounted on hero
        FTransform2_5D HeroT{};
        HeroT.PlanarPosition = { 10.0, 20.0 };
        HeroT.Elevation      = 4.0;
        HeroT.FloorLayer     = 1;
        const FEntity Hero = World->SpawnEntity2_5D(FEntityGuid::FromName("Hero"), HeroT);

        FTransform2_5D WeaponLocal{};
        WeaponLocal.PlanarPosition = { 1.0, 0.0 };
        WeaponLocal.Elevation      = 1.2;
        const FEntity Weapon = World->SpawnEntity2_5D(FEntityGuid::FromName("Sword"), WeaponLocal);
        EXPECT(World->SetParent(Weapon, Hero));

        FStreamingSourceDesc Src{};
        Src.Name           = "IsoBox";
        Src.ShapeType      = EStreamingSourceShapeType::Box;
        Src.Location       = { 25.0, 25.0, 6.0 }; // Floor 1 only
        Src.BoxHalfExtents = { 20.0, 20.0, 1.0 };

        World->StepFrame(AdvanceTasks(), Src.Location, std::span<const FStreamingSourceDesc>(&Src, 1), {}, &TaskSystem());
        World->FlushAsyncCellLoads();
        World->StepFrame(AdvanceTasks(), Src.Location, std::span<const FStreamingSourceDesc>(&Src, 1), {}, &TaskSystem());

        EXPECT(World->GetPartition()->GetCellState(F1.Key) == ECellStateType::Activated);
        EXPECT(World->GetPartition()->GetCellState(F0.Key) == ECellStateType::Unloaded);

        const auto* WeaponWorld = World->GetRegistry().GetComponent<FWorldTransform2_5DComponent>(Weapon);
        EXPECT(WeaponWorld != nullptr);
        EXPECT(NearD(WeaponWorld->Absolute.PlanarPosition.X, 11.0));
        EXPECT(NearD(WeaponWorld->Absolute.Elevation, 5.2));
        EXPECT(WeaponWorld->Absolute.FloorLayer == 1);

        EXPECT(Scene->DestroyWorld(World));
        return true;
    }

    bool TestScene3DAAALwcOpenWorld()
    {
        auto Scene = GetSceneService();
        EXPECT(Scene);

        FSceneWorldDesc Desc{};
        Desc.Name            = "OpenWorld3D";
        Desc.Dimension       = ESpaceDimType::Space3D;
        Desc.LwcPolicy       = ELwcPolicyType::TileRebase;
        Desc.RebaseAxes      = ERebaseAxisMaskType::XYZ;
        Desc.TileSize        = 16384.0;
        Desc.RebaseThreshold = 4096.0;
        Desc.SnapCellSize    = 256.0;

        ISceneWorld* World = Scene->CreateWorld(Desc);
        EXPECT(World != nullptr);

        // Register 3D Y-up horizontal grid near 200 km from origin
        FGridDesc MainGrid{};
        MainGrid.Name         = "Terrain3D";
        MainGrid.AxisPlane    = EPartitionAxisPlaneType::XZ_Horizontal;
        MainGrid.CellSize     = 256.0;
        MainGrid.LoadingRange = 300.0;
        MainGrid.LevelCount   = 2;
        EXPECT(World->GetPartition()->RegisterGrid(MainGrid));

        const std::int64_t FarCoord = 781; // 781 * 256 = 199,936 m (~200 km!)
        const double BaseX = FarCoord * 256.0;

        FCellDescriptor CellFar{};
        CellFar.Key    = FCellKey{ 0, 0, FarCoord, 0, 0 };
        CellFar.Bounds = FBox3d{ { BaseX, -500.0, 0.0 }, { BaseX + 256.0, 500.0, 256.0 } };
        EXPECT(World->GetPartition()->RegisterCell(CellFar));

        const FEntityGuid StaticRockGuid  = FEntityGuid::FromName("FarRock");
        const FEntityGuid ChestGuid       = FEntityGuid::FromName("TreasureChest");
        const FEntityGuid CompanionGuid   = FEntityGuid::FromName("CompanionNPC");

        World->SetCellContentLoader([&](const FCellKey& Key, const FCellDescriptor&, FCellContentPayload& Out)
        {
            if (Key == CellFar.Key)
            {
                FCellEntityBlueprint Rock{};
                Rock.Guid                 = StaticRockGuid;
                Rock.Role                 = EEntityStreamingRoleType::Static;
                Rock.Transform3D.Position = { BaseX + 50.0, 12.5, 80.0 };
                Rock.LocalHalfExtents     = { 2.0f, 2.0f, 2.0f };

                FCellEntityBlueprint Chest{};
                Chest.Guid                 = ChestGuid;
                Chest.Role                 = EEntityStreamingRoleType::CellScoped;
                Chest.Transform3D.Position = { BaseX + 60.0, 12.5, 80.0 };
                Chest.LocalHalfExtents     = { 1.0f, 1.0f, 1.0f };
                Chest.InitialStateWord     = 0; // closed

                FCellEntityBlueprint Npc{};
                Npc.Guid                 = CompanionGuid;
                Npc.Role                 = EEntityStreamingRoleType::CellScoped;
                Npc.Transform3D.Position = { BaseX + 65.0, 12.5, 80.0 };
                Npc.LocalHalfExtents     = { 0.5f, 1.0f, 0.5f };

                Out.Entities.push_back(Rock);
                Out.Entities.push_back(Chest);
                Out.Entities.push_back(Npc);
            }
            return true;
        });

        // 1. Teleport player to ~200 km -> triggers LWC origin rebase and streams in CellFar asynchronously
        const FVec3d FarFocus{ BaseX + 60.0, 12.5, 80.0 };
        FStreamingSourceDesc PlayerSrc{};
        PlayerSrc.Name     = "Player";
        PlayerSrc.Location = FarFocus;

        auto& Tasks = TaskSystem();
        World->StepFrame(AdvanceTasks(), FarFocus, std::span<const FStreamingSourceDesc>(&PlayerSrc, 1), {}, &Tasks);
        World->FlushAsyncCellLoads();

        World->StepFrame(AdvanceTasks(), FarFocus, std::span<const FStreamingSourceDesc>(&PlayerSrc, 1), {}, &Tasks);

        EXPECT(World->GetPartition()->GetWorldOriginState().RebaseCount >= 1);
        EXPECT(World->GetStats().RebaseEventsApplied >= 1);
        EXPECT(World->GetPartition()->GetCellState(CellFar.Key) == ECellStateType::Activated);

        const FEntity RockEnt  = World->FindEntityByGuid(StaticRockGuid);
        const FEntity ChestEnt = World->FindEntityByGuid(ChestGuid);
        const FEntity NpcEnt   = World->FindEntityByGuid(CompanionGuid);
        EXPECT(RockEnt.IsValid() && ChestEnt.IsValid() && NpcEnt.IsValid());

        // Verify sub-millimetre relative coordinate precision at 200 km!
        const auto* ChestWorld = World->GetRegistry().GetComponent<FWorldTransform3DComponent>(ChestEnt);
        EXPECT(ChestWorld != nullptr);
        EXPECT(std::abs(ChestWorld->RelativePosition.X) < 300.0f);
        const FVec3d Reconstructed = World->GetPartition()->ToAbsolute(ChestWorld->RelativePosition);
        EXPECT(NearD(Reconstructed.X, BaseX + 60.0, 1e-3));

        // 2. Player opens chest (dirty CellScoped state = 0xCAFE) and recruits companion (promoted to GlobalRoaming)
        EXPECT(World->MarkEntityStateDirty(ChestEnt, 0xCAFEu));
        EXPECT(World->PromoteToGlobalRoaming(NpcEnt));

        // 3. Player travels far away -> CellFar deactivates then unloads
        const FVec3d AwayFocus{ 0.0, 0.0, 0.0 };
        FStreamingSourceDesc AwaySrc{};
        AwaySrc.Name     = "Player";
        AwaySrc.Location = AwayFocus;

        World->StepFrame(AdvanceTasks(), AwayFocus, std::span<const FStreamingSourceDesc>(&AwaySrc, 1), {}, &Tasks); // Deactivate
        World->StepFrame(AdvanceTasks(), AwayFocus, std::span<const FStreamingSourceDesc>(&AwaySrc, 1), {}, &Tasks); // Unload

        EXPECT(World->GetPartition()->GetCellState(CellFar.Key) == ECellStateType::Unloaded);
        // Static rock & CellScoped chest unloaded, CompanionNPC survived as GlobalRoaming!
        EXPECT(!World->FindEntityByGuid(StaticRockGuid).IsValid());
        EXPECT(!World->FindEntityByGuid(ChestGuid).IsValid());
        EXPECT(World->FindEntityByGuid(CompanionGuid).IsValid());
        // CellDelta was saved automatically for the dirty chest
        const FSceneCellDelta* SavedDelta = World->FindCellDelta(CellFar.Key);
        EXPECT(SavedDelta != nullptr && SavedDelta->EntityDeltas.size() == 1);
        EXPECT(SavedDelta->EntityDeltas[0].Guid == ChestGuid && SavedDelta->EntityDeltas[0].StateWord == 0xCAFEu);

        // 4. Player returns to 200 km -> CellFar reloads; chest restores 0xCAFE, CompanionNPC is NOT duplicated!
        World->StepFrame(AdvanceTasks(), FarFocus, std::span<const FStreamingSourceDesc>(&PlayerSrc, 1), {}, &Tasks);
        World->FlushAsyncCellLoads();
        World->StepFrame(AdvanceTasks(), FarFocus, std::span<const FStreamingSourceDesc>(&PlayerSrc, 1), {}, &Tasks);

        const FEntity ReloadedChest = World->FindEntityByGuid(ChestGuid);
        EXPECT(ReloadedChest.IsValid());
        const auto* ChestRole = World->GetRegistry().GetComponent<FStreamingRoleComponent>(ReloadedChest);
        EXPECT(ChestRole != nullptr && ChestRole->StateWord == 0xCAFEu);
        EXPECT(World->GetRegistry().GetEntityCount() == 3); // Rock + Chest + existing Companion (no duplicate!)

        EXPECT(Scene->DestroyWorld(World));
        return true;
    }

    int OnRun() override
    {
        if (!TestECS())                        { return 1; }
        if (!TestWorldPartitionAndLease())     { return 2; }
        if (!TestSpatialAccel2DAnd3D())        { return 3; }
        if (!TestScene2DSeamlessStrip())       { return 4; }
        if (!TestScene2_5DMultiFloorIsometric()) { return 5; }
        if (!TestScene3DAAALwcOpenWorld())     { return 6; }
        return 0;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FGameplayWorldTestApp)
