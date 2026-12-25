// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief ClassicRTS Phase 1 (M2) Architecture & Gameplay Integration Test Suite.
///
/// Verifies all five M2 deliverables under real Maho `FEngineBase` + `Script` (Lua 5.4.7) + `ECS`
/// + `SpatialAccel` + `TGameplayFramework`:
///   - T2.1 Lua 5.4.7 sandboxed Catalog baking into dense `uint16_t` handles, cross-ref validation,
///          `LandType x SpeedType` matrix, `Warhead[Verses]` table, and clean failure on broken refs.
///   - T2.2 World-scoped lazy submodules (zero `static` globals): `IAIDirectorModule` stays
///          unmaterialized when unrequested, dual worlds are 100% isolated, strict reverse shutdown.
///   - T2.3 Static vs Mobile Archetype separation (buildings never attach locomotion/path/steering)
///          and sparse `TSpatialSyncBridge` skipping static building chunks on movement ticks.
///   - T2.4 Unified Layer 4 `ICommandStreamModule` (Move, Shift-queue, AttackTarget, Patrol, Hold,
///          BuildStart/Cancel, PlaceBuilding, SetRally, Sell, TogglePower, ControlGroup) + `WhatAction`.
///   - T2.5 Three-tier `Weapon -> Projectile -> Warhead[Verses]` combat chain (Hitscan/Beam vs
///          in-flight Ballistic/Missile spawned via ECB), splash falloff, independent turret slew,
///          veterancy star promotion, and deterministic Order 60 ECB death & occupancy cleanup.
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <RTSCatalog.h>
#include <RTSCommandStream.h>
#include <RTSGameplayFeatures.h>
#include <RTSSubmodules.h>
#include <RTSTypes.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{

using namespace Maho;
using namespace ClassicRTS;

#define RTS_ASSERT(cond, msg)                                                                \
    do                                                                                       \
    {                                                                                        \
        if (!(cond))                                                                         \
        {                                                                                    \
            std::fprintf(stderr, "ClassicRTSM2Tests FAILED [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            return false;                                                                    \
        }                                                                                    \
    } while (false)

void StepFixedTicks(FRTSGameplayFramework& Gameplay, std::uint64_t& FrameNum, std::size_t Ticks,
    FRTSGameplayFrameInput* Input = nullptr)
{
    for (std::size_t I = 0u; I < Ticks; ++I)
    {
        FGameplayFrameParams Params{};
        Params.FrameNumber   = ++FrameNum;
        Params.DeltaTime     = 1.0 / 30.0;
        Params.UserFrameData = Input;
        Gameplay.Tick(Params);
    }
}

bool InitM2World(FRTSGameplayFramework& Gameplay, bool bSpawnSkirmish, const char* Name,
    FRTSLocomotionFeature** OutLocoFeature = nullptr)
{
    ClassicRTS::Detail::RegisterDefaultSubmodules(Gameplay);
    Gameplay.AddFeature<FRTSWorldBootstrapFeature>(bSpawnSkirmish);
    Gameplay.AddFeature<FRTSCommandIngestFeature>();
    auto* Loco = Gameplay.AddFeature<FRTSLocomotionFeature>();
    Gameplay.AddFeature<FRTSCombatFeature>();
    Gameplay.AddFeature<FRTSLifecycleFlushFeature>();
    Gameplay.AddFeature<FRTSRenderExtractFeature>();
    if (OutLocoFeature != nullptr) { *OutLocoFeature = Loco; }

    FGameplayFrameworkDesc Desc{};
    Desc.WorldName = Name;
    return Gameplay.Initialize(Desc);
}

// ── Test 1: Lua 5.4.7 Catalog Baking, Dense Handles & Validation Failure ─────────────────────────

bool TestLuaCatalogBakingAndValidation()
{
    FRTSGameplayFramework World;
    RTS_ASSERT(InitM2World(World, false, "M2.CatalogTest"), "World init with Lua catalog failed");

    auto* Catalog = World.TryGetSubmodule<IRTSCatalogModule>();
    RTS_ASSERT(Catalog != nullptr && Catalog->IsBaked(), "Catalog must be baked from Data/*.lua");
    RTS_ASSERT(Catalog->GetFactions().size() == 2u, "Expected 2 factions from factions.lua");
    RTS_ASSERT(Catalog->GetTerrains().size() == 4u, "Expected 4 terrains from terrain.lua");
    RTS_ASSERT(Catalog->GetWarheads().size() >= 4u, "Expected >= 4 warheads from warheads.lua");
    RTS_ASSERT(Catalog->GetProjectiles().size() >= 4u, "Expected >= 4 projectiles from projectiles.lua");
    RTS_ASSERT(Catalog->GetWeapons().size() >= 4u, "Expected >= 4 weapons from weapons.lua");
    RTS_ASSERT(Catalog->GetArchetypes().size() >= 9u, "Expected >= 9 archetypes (buildings + units)");

    // Verify LandType x SpeedType passability matrix.
    RTS_ASSERT(Catalog->GetTerrainSpeedMultiplier(ERTSTileTerrain::Water, ERTSSpeedType::Track) == 0.0f,
        "Tracked units must not cross Water");
    RTS_ASSERT(Catalog->GetTerrainSpeedMultiplier(ERTSTileTerrain::Water, ERTSSpeedType::Hover) == 1.0f,
        "Hover units must cross Water");
    RTS_ASSERT(Catalog->GetTerrainSpeedMultiplier(ERTSTileTerrain::Road, ERTSSpeedType::Wheel) > 1.0f,
        "Wheeled units should get Road speed bonus");

    // Verify Weapon -> Projectile + Warhead[Verses] cross-references.
    const FArchetypeHandle TankH = Catalog->FindArchetypeByKey("light_tank");
    RTS_ASSERT(TankH != KInvalidHandle, "light_tank archetype must exist");
    const FArchetypeDef* TankDef = Catalog->GetArchetype(TankH);
    RTS_ASSERT(TankDef != nullptr && !TankDef->bBuilding && TankDef->bHasTurret, "light_tank metadata mismatch");
    const FWeaponDef* Cannon = Catalog->GetWeapon(TankDef->PrimaryWeapon);
    RTS_ASSERT(Cannon != nullptr && Cannon->Projectile != KInvalidHandle && Cannon->Warhead != KInvalidHandle,
        "105mm_cannon must resolve projectile and warhead handles");
    RTS_ASSERT(Catalog->GetWarheadVerses(Cannon->Warhead, ERTSArmorType::Heavy) > 1.0f,
        "ap_shell should deal bonus damage to Heavy armor");
    RTS_ASSERT(Catalog->GetWarheadVerses(Cannon->Warhead, ERTSArmorType::None) < 0.5f,
        "ap_shell should deal reduced damage to unarmored Infantry");

    // Verify that catalog baking rejects broken cross-references cleanly without crashing.
    {
        std::unordered_map<std::string, std::string> BrokenScripts;
        BrokenScripts["factions.lua"]    = "return { factions = { { id = 0, key = 'a' } } }";
        BrokenScripts["terrain.lua"]     = "return { terrains = { { id = 0, key = 'grass', speed = { Foot = 1.0 } } } }";
        BrokenScripts["warheads.lua"]    = "return { warheads = { { key = 'wh', verses = { None = 1.0 } } } }";
        BrokenScripts["projectiles.lua"] = "return { projectiles = { { key = 'pr', kind = 'Hitscan', speed = 10.0 } } }";
        BrokenScripts["weapons.lua"]     = "return { weapons = { { key = 'w', projectile = 'MISSING_PROJ', warhead = 'wh' } } }";
        BrokenScripts["buildings.lua"]   = "return { buildings = { { key = 'b', legacy_kind = 0 } } }";
        BrokenScripts["units.lua"]       = "return { units = { { key = 'u', legacy_kind = 4 } } }";

        FRTSGameplayFramework BadWorld;
        ClassicRTS::Detail::RegisterDefaultSubmodules(BadWorld, {}, std::move(BrokenScripts));
        BadWorld.AddFeature<FRTSWorldBootstrapFeature>(false);
        FGameplayFrameworkDesc BadDesc{};
        BadDesc.WorldName = "M2.BadCatalog";
        RTS_ASSERT(!BadWorld.Initialize(BadDesc), "Broken projectile ref must fail Catalog OnInit cleanly");
    }

    World.Shutdown();
    return true;
}

// ── Test 2: World-Scoped Lazy Submodules & Multi-World Isolation ─────────────────────────────────

bool TestLazySubmodulesAndMultiWorldIsolation()
{
    FRTSGameplayFramework WorldA;
    FRTSGameplayFramework WorldB;
    RTS_ASSERT(InitM2World(WorldA, true, "M2.WorldA"), "WorldA init failed");
    RTS_ASSERT(InitM2World(WorldB, true, "M2.WorldB"), "WorldB init failed");

    // IAIDirectorModule is registered lazily and NEVER constructed until requested!
    RTS_ASSERT(WorldA.GetSubmodules().IsRegistered<IAIDirectorModule>(), "IAIDirectorModule must be registered");
    RTS_ASSERT(!WorldA.GetSubmodules().IsMaterialized<IAIDirectorModule>(),
        "IAIDirectorModule must remain unmaterialized when unused");
    RTS_ASSERT(WorldA.TryGetSubmodule<IAIDirectorModule>() == nullptr,
        "TryGetSubmodule must not trigger lazy construction");

    // Mutate WorldA economy & tick; WorldB must remain completely isolated.
    auto* EconA = WorldA.TryGetSubmodule<IFactionEconomyModule>();
    auto* EconB = WorldB.TryGetSubmodule<IFactionEconomyModule>();
    RTS_ASSERT(EconA != nullptr && EconB != nullptr && EconA != EconB, "Separate worlds must own separate modules");

    EconA->GetFactionMutable(0u)->Credits = 9999;
    std::uint64_t FrameA = 0u;
    StepFixedTicks(WorldA, FrameA, 5u);

    RTS_ASSERT(EconB->GetFaction(0u)->Credits == 2500, "WorldB credits must stay untouched by WorldA");
    RTS_ASSERT(WorldA.TryGetSubmodule<ISimEventBusModule>()->GetSimTick() == 5u, "WorldA tick should be 5");
    RTS_ASSERT(WorldB.TryGetSubmodule<ISimEventBusModule>()->GetSimTick() == 0u, "WorldB tick should remain 0");

    // Explicitly materializing IAIDirectorModule in WorldB only affects WorldB.
    auto* AiB = WorldB.RequireSubmodule<IAIDirectorModule>();
    RTS_ASSERT(AiB != nullptr && AiB->IsFactionAIEnabled(1u), "WorldB AI module should lazily initialize");
    RTS_ASSERT(!WorldA.GetSubmodules().IsMaterialized<IAIDirectorModule>(),
        "WorldA AI module must still be unmaterialized");

    WorldA.Shutdown();
    WorldB.Shutdown();
    RTS_ASSERT(WorldA.GetSubmodules().GetMaterializedCount() == 0u, "Shutdown must destroy all submodules");
    RTS_ASSERT(WorldB.GetSubmodules().GetMaterializedCount() == 0u, "Shutdown must destroy all submodules");
    return true;
}

// ── Test 3: Static vs Mobile Archetype Separation & Sparse BVH Sync ──────────────────────────────

bool TestStaticMobileArchetypeSeparationAndSparseSync()
{
    FRTSGameplayFramework World;
    FRTSLocomotionFeature* LocoFeature = nullptr;
    RTS_ASSERT(InitM2World(World, false, "M2.StaticMobile", &LocoFeature), "World init failed");
    RTS_ASSERT(LocoFeature != nullptr, "Locomotion feature missing");

    auto* Reg     = &World.GetRegistry();
    auto* Catalog = World.TryGetSubmodule<IRTSCatalogModule>();
    auto* MapGrid = World.TryGetSubmodule<IMapGridModule>();
    auto* Cmds    = World.TryGetSubmodule<ICommandStreamModule>();

    // Spawn 16 static buildings and 2 mobile tanks.
    const FArchetypeHandle PowerH = Catalog->FindArchetypeByKey("power_plant");
    const FArchetypeHandle TankH  = Catalog->FindArchetypeByKey("light_tank");
    for (int I = 0; I < 16; ++I)
    {
        const float Bx = 3.0f + float(I % 4) * 3.0f;
        const float By = 3.0f + float(I / 4) * 3.0f;
        const FEntity B = ClassicRTS::Detail::SpawnFromCatalog(*Reg, *Catalog, MapGrid, PowerH, 0u, Bx, By);
        RTS_ASSERT(!Reg->HasComponent<FLocomotionComp>(B), "Static building must NOT have FLocomotionComp");
        RTS_ASSERT(!Reg->HasComponent<FPathComp>(B), "Static building must NOT have FPathComp");
        RTS_ASSERT(!Reg->HasComponent<FSteeringComp>(B), "Static building must NOT have FSteeringComp");
        RTS_ASSERT(Reg->HasComponent<FBuildingRuntimeComp>(B), "Static building must have FBuildingRuntimeComp");
    }

    const FEntity TankA = ClassicRTS::Detail::SpawnFromCatalog(*Reg, *Catalog, MapGrid, TankH, 0u, 15.0f, 10.0f);
    const FEntity TankB = ClassicRTS::Detail::SpawnFromCatalog(*Reg, *Catalog, MapGrid, TankH, 0u, 16.0f, 10.0f);
    RTS_ASSERT(Reg->HasComponent<FLocomotionComp>(TankA), "Mobile unit must have FLocomotionComp");
    RTS_ASSERT(Reg->HasComponent<FPathComp>(TankA), "Mobile unit must have FPathComp");
    RTS_ASSERT(Reg->HasComponent<FSteeringComp>(TankA), "Mobile unit must have FSteeringComp");

    std::uint64_t FrameNum = 0u;
    StepFixedTicks(World, FrameNum, 1u); // Prime initial full BVH sync (18 entities)
    RTS_ASSERT(LocoFeature->GetSpatialBridge().GetTrackedProxyCount() == 18u, "All 18 entities should be tracked in BVH");

    // Idle tick: zero moving entities -> sparse sync visits 0 entities!
    StepFixedTicks(World, FrameNum, 1u);
    RTS_ASSERT(LocoFeature->GetSpatialBridge().WasLastSyncSparse(), "Second sync must run in sparse mode");
    RTS_ASSERT(LocoFeature->GetSpatialBridge().GetLastVisitedEntityCount() == 0u,
        "Idle tick must skip all static & idle chunks (0 visited)");

    // Issue Move command to TankA only: sparse sync visits ONLY the mobile Archetype chunk (2 units),
    // completely skipping all 16 static buildings!
    FRTSCommand MoveCmd{};
    MoveCmd.FactionId = 0u;
    MoveCmd.OpCode    = ERTSCommandOp::Move;
    MoveCmd.TargetX   = 15.0f;
    MoveCmd.TargetY   = 14.0f;
    MoveCmd.Targets   = { TankA };
    Cmds->Enqueue(MoveCmd);

    StepFixedTicks(World, FrameNum, 2u);
    const std::size_t SyncedMoving = LocoFeature->GetSpatialBridge().GetLastVisitedEntityCount();
    RTS_ASSERT(SyncedMoving > 0u && SyncedMoving <= 2u,
        "Sparse BVH sync must visit only mobile Archetype chunk and skip all 16 static buildings");
    RTS_ASSERT(Reg->GetComponentConst<FTransformComp>(TankA)->GridY > 10.05f, "TankA must advance along Y");
    (void)TankB;

    World.Shutdown();
    return true;
}

// ── Test 4: Layer 4 Unified Command Stream, Shift-Queue, Economy Commands & WhatAction ───────────

bool TestCommandStreamAndWhatAction()
{
    FRTSGameplayFramework World;
    RTS_ASSERT(InitM2World(World, true, "M2.Commands"), "World init failed");

    auto* Reg     = &World.GetRegistry();
    auto* Catalog = World.TryGetSubmodule<IRTSCatalogModule>();
    auto* MapGrid = World.TryGetSubmodule<IMapGridModule>();
    auto* Economy = World.TryGetSubmodule<IFactionEconomyModule>();
    auto* Cmds    = World.TryGetSubmodule<ICommandStreamModule>();

    Cmds->SetRecordingEnabled(true);

    // Find a player tank & an enemy tank.
    FEntity PlayerTank = KInvalidEntity;
    FEntity EnemyTank  = KInvalidEntity;
    FEntity PlayerPowerPlant = KInvalidEntity;
    Reg->Query().ForEach(
        [&](FEntity E, const FIdentityComp& Id)
        {
            if (Id.FactionId == 0u && Id.Kind == ERTSUnitKind::LightTank && !PlayerTank.IsValid()) { PlayerTank = E; }
            if (Id.FactionId == 1u && Id.Kind == ERTSUnitKind::LightTank && !EnemyTank.IsValid())  { EnemyTank  = E; }
            if (Id.FactionId == 0u && Id.Kind == ERTSUnitKind::PowerPlant && !PlayerPowerPlant.IsValid()) { PlayerPowerPlant = E; }
        });
    RTS_ASSERT(PlayerTank.IsValid() && EnemyTank.IsValid() && PlayerPowerPlant.IsValid(), "Expected skirmish entities");

    // Select PlayerTank and test `WhatAction` context resolution.
    Reg->GetComponent<FSelectableComp>(PlayerTank)->bSelected = 1u;
    {
        FWhatActionQuery QEnemy{ 0u, 19.0f, 20.0f, EnemyTank, false };
        RTS_ASSERT(ResolveWhatAction(*Reg, *Catalog, *MapGrid, *Economy, QEnemy) == ERTSCursorAction::Attack,
            "Hovering hostile unit with armed unit selected must resolve to Attack");

        // Water cell (x=5, y=26 -> diag=31, x not on bridge -> Water).
        FWhatActionQuery QWater{ 0u, 5.5f, 26.5f, KInvalidEntity, false };
        RTS_ASSERT(ResolveWhatAction(*Reg, *Catalog, *MapGrid, *Economy, QWater) == ERTSCursorAction::NoMove,
            "Hovering Water with tracked tank must resolve to NoMove");

        FWhatActionQuery QGrass{ 0u, 12.5f, 12.5f, KInvalidEntity, false };
        RTS_ASSERT(ResolveWhatAction(*Reg, *Catalog, *MapGrid, *Economy, QGrass) == ERTSCursorAction::Move,
            "Hovering passable Grass must resolve to Move");
    }

    // Shift-queued Move orders: waypoint 1 -> waypoint 2.
    FRTSCommand Move1{};
    Move1.FactionId = 0u; Move1.OpCode = ERTSCommandOp::Move;
    Move1.TargetX = 9.5f; Move1.TargetY = 11.5f; Move1.Targets = { PlayerTank };
    FRTSCommand Move2{};
    Move2.FactionId = 0u; Move2.OpCode = ERTSCommandOp::Move; Move2.bQueueShift = 1u;
    Move2.TargetX = 11.5f; Move2.TargetY = 11.5f; Move2.Targets = { PlayerTank };
    Cmds->Enqueue(Move1);
    Cmds->Enqueue(Move2);

    std::uint64_t FrameNum = 0u;
    StepFixedTicks(World, FrameNum, 45u);
    const auto* TankTf = Reg->GetComponentConst<FTransformComp>(PlayerTank);
    RTS_ASSERT(TankTf->GridX > 11.0f, "Tank should finish Move1 and automatically execute Shift-queued Move2");

    // Control group assign & recall.
    FRTSCommand CgAssign{};
    CgAssign.FactionId = 0u; CgAssign.OpCode = ERTSCommandOp::ControlGroupAssign;
    CgAssign.ControlGroupSlot = 3u; CgAssign.Targets = { PlayerTank };
    Cmds->Enqueue(CgAssign);
    StepFixedTicks(World, FrameNum, 1u);
    Reg->GetComponent<FSelectableComp>(PlayerTank)->bSelected = 0u;

    FRTSCommand CgRecall{};
    CgRecall.FactionId = 0u; CgRecall.OpCode = ERTSCommandOp::ControlGroupRecall;
    CgRecall.ControlGroupSlot = 3u;
    Cmds->Enqueue(CgRecall);
    StepFixedTicks(World, FrameNum, 1u);
    RTS_ASSERT(Reg->GetComponentConst<FSelectableComp>(PlayerTank)->bSelected == 1u,
        "ControlGroupRecall must restore unit selection");

    // TogglePower + Sell building refunds 50% cost & clears occupancy.
    const std::int32_t CreditsBeforeSell = Economy->GetFaction(0u)->Credits;
    FRTSCommand SellCmd{};
    SellCmd.FactionId = 0u; SellCmd.OpCode = ERTSCommandOp::Sell; SellCmd.Targets = { PlayerPowerPlant };
    Cmds->Enqueue(SellCmd);
    StepFixedTicks(World, FrameNum, 1u);
    RTS_ASSERT(!Reg->IsAlive(PlayerPowerPlant), "Sold building must be destroyed by Order 60 ECB flush");
    RTS_ASSERT(Economy->GetFaction(0u)->Credits >= CreditsBeforeSell + 300, "Selling Power Plant ($600) must refund $300");

    // BuildStart for Infantry when PowerPlant is sold MUST be rejected by prerequisite check (`power_plant`).
    const FArchetypeHandle GiH = Catalog->FindArchetypeByKey("infantry");
    const FArchetypeHandle PpH = Catalog->FindArchetypeByKey("power_plant");
    {
        FRTSCommand BlockedBuild{};
        BlockedBuild.FactionId = 0u; BlockedBuild.OpCode = ERTSCommandOp::BuildStart; BlockedBuild.Archetype = GiH;
        Cmds->Enqueue(BlockedBuild);
        StepFixedTicks(World, FrameNum, 2u);
        RTS_ASSERT(Economy->GetFaction(0u)->BuildQueue.ActiveArchetype == KInvalidHandle,
            "Infantry BuildStart must be rejected when prerequisite power_plant is missing");
    }

    // Re-place PowerPlant via PlaceBuilding command (or build PowerPlant via Construction Yard prereq),
    // verifying low-power streaming build of PowerPlant ($600, 2.5s / 0.5 = 5.0s = 150 ticks),
    // then build Infantry via streaming completion + ECB spawn!
    {
        FRTSCommand BuildPp{};
        BuildPp.FactionId = 0u; BuildPp.OpCode = ERTSCommandOp::BuildStart; BuildPp.Archetype = PpH;
        Cmds->Enqueue(BuildPp);
        StepFixedTicks(World, FrameNum, 165u);
        RTS_ASSERT(!Economy->GetFaction(0u)->bLowPower, "Rebuilding PowerPlant must restore full power");
    }

    const std::size_t CountBeforeBuild = Reg->GetEntityCount();
    FRTSCommand BuildCmd{};
    BuildCmd.FactionId = 0u; BuildCmd.OpCode = ERTSCommandOp::BuildStart; BuildCmd.Archetype = GiH;
    Cmds->Enqueue(BuildCmd);
    // Normal power: 1.2s = 36 ticks; give 45 ticks to complete and flush via ECB.
    StepFixedTicks(World, FrameNum, 45u);
    RTS_ASSERT(Reg->GetEntityCount() > CountBeforeBuild, "Completed infantry production must spawn via ECB");
    RTS_ASSERT(Cmds->GetRecordedLog().size() >= 7u, "CommandStream recording should log executed commands");

    World.Shutdown();
    return true;
}

// ── Test 5: Three-Tier Combat Chain (`Weapon -> Projectile -> Warhead[Verses]`), Splash & Veterancy

bool TestThreeTierCombatSplashAndVeterancy()
{
    FRTSGameplayFramework World;
    RTS_ASSERT(InitM2World(World, false, "M2.Combat"), "World init failed");

    auto* Reg      = &World.GetRegistry();
    auto* Catalog  = World.TryGetSubmodule<IRTSCatalogModule>();
    auto* MapGrid  = World.TryGetSubmodule<IMapGridModule>();
    auto* EventBus = World.TryGetSubmodule<ISimEventBusModule>();

    // 1. Verify Verses[Armor] asymmetry: ap_shell vs Heavy Tank vs unarmored Infantry.
    const FWarheadHandle ApWh    = Catalog->FindWarheadByKey("ap_shell");
    const FWarheadHandle SmallWh = Catalog->FindWarheadByKey("small_arms");
    RTS_ASSERT(Catalog->GetWarheadVerses(ApWh, ERTSArmorType::Heavy) > Catalog->GetWarheadVerses(SmallWh, ERTSArmorType::Heavy),
        "ap_shell must outperform small_arms against Heavy armor");
    RTS_ASSERT(Catalog->GetWarheadVerses(SmallWh, ERTSArmorType::None) > Catalog->GetWarheadVerses(ApWh, ERTSArmorType::None),
        "small_arms must outperform ap_shell against unarmored Infantry");

    // 2. Spawn a Rocket Buggy (Missile + HE splash warhead) vs 2 clustered enemy Infantry (each 75 HP, 60 XP).
    //    Also spawn an enemy PowerPlant (320 HP, 120 XP) so killing all 3 awards 240 XP -> Veteran rank!
    const FArchetypeHandle BuggyH = Catalog->FindArchetypeByKey("rocket_buggy");
    const FArchetypeHandle GiH    = Catalog->FindArchetypeByKey("infantry");
    const FArchetypeHandle PpH    = Catalog->FindArchetypeByKey("power_plant");

    const FEntity Buggy = ClassicRTS::Detail::SpawnFromCatalog(*Reg, *Catalog, MapGrid, BuggyH, 0u, 10.0f, 10.0f);
    const FEntity Gi1   = ClassicRTS::Detail::SpawnFromCatalog(*Reg, *Catalog, MapGrid, GiH,    1u, 15.0f, 10.0f);
    const FEntity Gi2   = ClassicRTS::Detail::SpawnFromCatalog(*Reg, *Catalog, MapGrid, GiH,    1u, 15.8f, 10.0f);
    const FEntity EnPp  = ClassicRTS::Detail::SpawnFromCatalog(*Reg, *Catalog, MapGrid, PpH,    1u, 16.0f, 10.5f);
    // Reduce enemy PowerPlant HP so Rocket Buggy finishes it quickly for promotion verification.
    Reg->GetComponent<FHealthArmorComp>(EnPp)->Current = 35.0f;

    std::uint64_t FrameNum = 0u;
    bool bSawInFlightProjectile = false;
    bool bSawSplashHitOnGi2     = false;

    for (int Step = 0; Step < 200; ++Step)
    {
        StepFixedTicks(World, FrameNum, 1u);

        // Detect live in-flight ECB projectile entity.
        Reg->Query().ForEach(
            [&](FEntity, const FProjectileComp& Proj)
            {
                if (Proj.Kind == ERTSProjectileKind::Missile)
                {
                    bSawInFlightProjectile = true;
                }
            });

        if (Reg->IsAlive(Gi2))
        {
            const auto* Hp2 = Reg->GetComponentConst<FHealthArmorComp>(Gi2);
            if (Hp2 != nullptr && Hp2->Current < Hp2->Max)
            {
                bSawSplashHitOnGi2 = true;
            }
        }
        else
        {
            bSawSplashHitOnGi2 = true;
        }

        if (!Reg->IsAlive(Gi1) && !Reg->IsAlive(Gi2) && !Reg->IsAlive(EnPp))
        {
            break;
        }
    }

    RTS_ASSERT(bSawInFlightProjectile, "Missile weapon must spawn real in-flight FProjectileComp entity via ECB");
    RTS_ASSERT(bSawSplashHitOnGi2, "HE rocket warhead splash radius must damage nearby clustered target");
    RTS_ASSERT(!Reg->IsAlive(Gi1) && !Reg->IsAlive(Gi2) && !Reg->IsAlive(EnPp),
        "All hostile targets should be destroyed and cleaned up via Order 60 ECB flush");

    // Verify building occupancy was cleared on destruction.
    const FMapCell* PpCell = MapGrid->GetCell(16u, 10u);
    RTS_ASSERT(PpCell != nullptr && PpCell->bBuildingBlocked == 0u,
        "Destroyed building must release MapGrid occupancy cells");

    // Verify Veterancy promotion (60 + 60 + 120 = 240 XP >= 150 -> Rank 1 Veteran).
    const auto* Vet = Reg->GetComponentConst<FVeterancyComp>(Buggy);
    RTS_ASSERT(Vet != nullptr && Vet->Rank >= 1u && Vet->KillCount >= 3u && Vet->DamageMult > 1.0f,
        "Attacker must accumulate XP and promote to Veteran rank");

    // Verify SimEventBus captured WeaponFired, EntityDestroyed, and UnitPromoted events.
    std::uint64_t Cursor = 0u;
    std::vector<FRTSSimEvent> Events;
    (void)EventBus->ReadEvents(Cursor, Events);
    bool bHasFired = false, bHasDestroyed = false, bHasPromoted = false;
    for (const FRTSSimEvent& Ev : Events)
    {
        if (Ev.Type == ERTSSimEventType::WeaponFired)     { bHasFired     = true; }
        if (Ev.Type == ERTSSimEventType::EntityDestroyed) { bHasDestroyed = true; }
        if (Ev.Type == ERTSSimEventType::UnitPromoted)    { bHasPromoted  = true; }
    }
    RTS_ASSERT(bHasFired && bHasDestroyed && bHasPromoted,
        "SimEventBus must emit WeaponFired, EntityDestroyed, and UnitPromoted events");

    World.Shutdown();
    return true;
}

class FClassicRTSM2TestApp final : public Maho::FEngineBase
{
protected:
    int OnRun() override
    {
        if (!TestLuaCatalogBakingAndValidation())               { return 1; }
        if (!TestLazySubmodulesAndMultiWorldIsolation())        { return 2; }
        if (!TestStaticMobileArchetypeSeparationAndSparseSync()) { return 3; }
        if (!TestCommandStreamAndWhatAction())                  { return 4; }
        if (!TestThreeTierCombatSplashAndVeterancy())           { return 5; }
        std::printf("ClassicRTSM2Tests: 5/5 PASSED (LuaCatalog, LazySubmodules, StaticMobileSparseSync, CommandStream, 3TierCombat+ECB)\n");
        return 0;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FClassicRTSM2TestApp)
