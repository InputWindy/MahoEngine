// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief ClassicRTS Layer 3 Serial-First pluggable `IGameplayFeature` suite running on `FRTSGameplayFramework`.
///
/// Pipeline order (deterministic Serial-First `Query().ForEach(...)`, zero lockstep ambiguity):
///   - `FRTSWorldBootstrapFeature` (Order  5): materializes World-scoped submodules, spawns catalog-driven
///                                             skirmish forces (static vs mobile Archetype split), recomputes
///                                             power/tech/pop balance, advances streaming production queues.
///   - `FRTSCommandIngestFeature`  (Order 10): Layer 4 -> Layer 3 gate. Translates host/UI input into
///                                             `FRTSCommand`s, resolves `WhatAction` cursor intent, and
///                                             drains all due commands from `ICommandStreamModule`.
///   - `FRTSLocomotionFeature`     (Order 30): mission & Shift-queue advancement, harvester ore loop via
///                                             safe `FDockLeaseComp` (`FEntity` handle), Lua `terrain.lua`
///                                             `LandType x SpeedType` movement (mobile Archetypes ONLY),
///                                             and sparse `TSpatialSyncBridge<FSpatialBoundsComp>` BVH sync.
///   - `FRTSCombatFeature`         (Order 50): three-tier `Weapon -> Projectile -> Warhead[Verses]` combat
///                                             chain, independent turret tracking, splash falloff, XP &
///                                             veterancy star promotion, ECB projectile spawning.
///   - `FRTSLifecycleFlushFeature` (Order 60): deterministic `FEntityCommandBuffer` playback, death &
///                                             building occupancy cleanup, per-faction Fog of War pass.
///   - `FRTSRenderExtractFeature`  (Order 90): one-way read-only `FRTSRenderPacket` extraction & isometric
///                                             painter's depth sort (strict Sim / Render physical isolation).
#pragma once

#include "RTSCatalog.h"
#include "RTSCommandStream.h"
#include "RTSSubmodules.h"
#include "RTSTypes.h"

#include <ECS/EntityCommandBuffer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ClassicRTS
{

/// @brief World-scoped Entity Command Buffer host so features record structural mutations
///        (projectile spawn, unit production, entity destruction) without static globals and
///        `FRTSLifecycleFlushFeature` (Order 60) flushes them deterministically once per tick.
class FRTSLifecycleEcbModule final : public Maho::IGameplaySubmodule
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.LifecycleEcb"; }

    bool OnInit(const Maho::FGameplayContext&) override
    {
        Ecb.Clear();
        return true;
    }

    void OnShutdown(const Maho::FGameplayContext&) noexcept override
    {
        Ecb.Clear();
    }

    [[nodiscard]] Maho::FEntityCommandBuffer& GetBuffer() noexcept { return Ecb; }

private:
    Maho::FEntityCommandBuffer Ecb{ 1u };
};

namespace Detail
{

constexpr float KPi    = 3.14159265358979323846f;
constexpr float KTwoPi = 6.28318530717958647692f;

[[nodiscard]] inline float WrapAngle(float Rad) noexcept
{
    while (Rad > KPi)  { Rad -= KTwoPi; }
    while (Rad < -KPi) { Rad += KTwoPi; }
    return Rad;
}

[[nodiscard]] inline float StepAngleToward(float Current, float Target, float MaxDelta) noexcept
{
    const float Diff = WrapAngle(Target - Current);
    if (std::fabs(Diff) <= MaxDelta) { return Target; }
    return WrapAngle(Current + (Diff > 0.0f ? MaxDelta : -MaxDelta));
}

[[nodiscard]] inline Maho::FAabb3 MakeUnitBounds(float GridX, float GridY, std::uint8_t Footprint) noexcept
{
    const float Half = 0.45f * static_cast<float>(Footprint);
    return Maho::FAabb3{
        Maho::FVec3{ GridX - Half, GridY - Half, 0.0f },
        Maho::FVec3{ GridX + Half, GridY + Half, 1.0f }
    };
}

/// @brief Registers all ClassicRTS M2 World-scoped lazy submodules onto a `TGameplayFramework`.
///        Submodules are NOT constructed until first `Require<T>()` (so e.g. `IAIDirectorModule`
///        incurs zero allocation when unused).
inline void RegisterDefaultSubmodules(FRTSGameplayFramework& Gameplay,
    std::string DataDirOverride = {},
    std::unordered_map<std::string, std::string> InMemoryScripts = {})
{
    (void)Gameplay.RegisterLazySubmoduleType<IRTSCatalogModule, FRTSLuaCatalogModule>(
        std::move(DataDirOverride), std::move(InMemoryScripts));
    (void)Gameplay.RegisterLazySubmoduleType<IMapGridModule, FRTSMapGridModule>();
    (void)Gameplay.RegisterLazySubmoduleType<IFogShroudModule, FRTSFogShroudModule>();
    (void)Gameplay.RegisterLazySubmoduleType<IFactionEconomyModule, FRTSFactionEconomyModule>();
    (void)Gameplay.RegisterLazySubmoduleType<ISimEventBusModule, FRTSSimEventBusModule>();
    (void)Gameplay.RegisterLazySubmoduleType<IAIDirectorModule, FRTSAIDirectorModule>();
    (void)Gameplay.RegisterLazySubmoduleType<ICommandStreamModule, FRTSCommandStreamModule>();
    (void)Gameplay.RegisterLazySubmoduleType<FRTSLifecycleEcbModule, FRTSLifecycleEcbModule>();
}

/// @brief Spawns an entity directly from baked Catalog definition (zero hardcoded stats).
///        Enforces strict static vs mobile Archetype separation: buildings NEVER attach
///        `FLocomotionComp`, `FPathComp`, or `FSteeringComp`.
inline Maho::FEntity SpawnFromCatalog(
    Maho::IECSRegistry& Registry,
    const IRTSCatalogModule& Catalog,
    IMapGridModule* MapGrid,
    FArchetypeHandle ArchetypeHandle,
    std::uint8_t FactionId,
    float GridX,
    float GridY)
{
    const FArchetypeDef* Def = Catalog.GetArchetype(ArchetypeHandle);
    if (Def == nullptr) { return Maho::KInvalidEntity; }

    const Maho::FEntity E = Registry.CreateEntity();

    FIdentityComp Id{};
    Id.Archetype   = Def->Handle;
    Id.Kind        = Def->Kind;
    Id.FactionId   = FactionId;
    Id.Footprint   = Def->Footprint;
    Id.bBuilding   = Def->bBuilding ? 1u : 0u;
    Id.SightRadius = Def->SightRadius;
    (void)Registry.AddComponent<FIdentityComp>(E, Id);
    (void)Registry.AddComponent<FTransformComp>(E, FTransformComp{ GridX, GridY, 0.0f, 0.0f });
    (void)Registry.AddComponent<FHealthArmorComp>(E, FHealthArmorComp{ Def->MaxHp, Def->MaxHp, Def->Armor, 0u, 0u });
    (void)Registry.AddComponent<FSpatialBoundsComp>(E, FSpatialBoundsComp{ MakeUnitBounds(GridX, GridY, Def->Footprint) });
    (void)Registry.AddComponent<FSelectableComp>(E, FSelectableComp{ 0u, {} });

    if (Def->bBuilding)
    {
        FBuildingRuntimeComp Bld{};
        Bld.PowerDelta    = Def->PowerDelta;
        Bld.bPowerEnabled = 1u;
        Bld.bIsRefinery   = Def->bIsRefinery ? 1u : 0u;
        Bld.bIsPrimary    = 1u;
        Bld.RallyX        = GridX + 2.0f;
        Bld.RallyY        = GridY + 2.0f;
        (void)Registry.AddComponent<FBuildingRuntimeComp>(E, Bld);
        if (MapGrid != nullptr)
        {
            MapGrid->SetBuildingOccupancy(GridX, GridY, Def->Footprint, E, true);
        }
    }
    else
    {
        // Mobile-only Archetype components.
        FLocomotionComp Loco{};
        Loco.BaseType     = Def->Locomotor;
        Loco.OverrideType = ERTSLocomotorType::None;
        Loco.SpeedType    = Def->SpeedType;
        Loco.bHasMoveGoal = 0u;
        Loco.BaseSpeed    = Def->Speed;
        Loco.TurnRate     = Def->TurnRate;
        Loco.GoalX        = GridX;
        Loco.GoalY        = GridY;
        (void)Registry.AddComponent<FLocomotionComp>(E, Loco);
        (void)Registry.AddComponent<FPathComp>(E, FPathComp{});
        (void)Registry.AddComponent<FSteeringComp>(E, FSteeringComp{ 0.0f, 0.0f, 0.42f });
        (void)Registry.AddComponent<FMissionComp>(E, FMissionComp{});
        (void)Registry.AddComponent<FDockLeaseComp>(E, FDockLeaseComp{});
    }

    if (Def->PrimaryWeapon != KInvalidHandle || Def->SecondaryWeapon != KInvalidHandle)
    {
        FWeaponRuntimeComp Wep{};
        Wep.PrimaryWeapon   = Def->PrimaryWeapon;
        Wep.SecondaryWeapon = Def->SecondaryWeapon;
        Wep.TurretTurnRate  = Def->TurretTurnRate;
        Wep.bHasTurret      = Def->bHasTurret ? 1u : 0u;
        (void)Registry.AddComponent<FWeaponRuntimeComp>(E, Wep);
        (void)Registry.AddComponent<FVeterancyComp>(E, FVeterancyComp{});
    }

    if (Def->bIsHarvester)
    {
        FHarvesterComp Harv{};
        Harv.Cargo      = 0.0f;
        Harv.MaxCargo   = (Def->MaxCargo > 0.0f) ? Def->MaxCargo : 400.0f;
        Harv.GatherRate = (Def->GatherRate > 0.0f) ? Def->GatherRate : 90.0f;
        Harv.bReturning = 0u;
        (void)Registry.AddComponent<FHarvesterComp>(E, Harv);
    }

    return E;
}

/// @brief Records an ECB entity spawn for a mobile unit produced by a factory (flushed at Order 60).
inline void QueueMobileUnitSpawnViaEcb(
    Maho::FEntityCommandBuffer::FParallelWriter& Writer,
    const FArchetypeDef& Def,
    std::uint8_t FactionId,
    float GridX,
    float GridY)
{
    FIdentityComp Id{};
    Id.Archetype   = Def.Handle;
    Id.Kind        = Def.Kind;
    Id.FactionId   = FactionId;
    Id.Footprint   = Def.Footprint;
    Id.bBuilding   = 0u;
    Id.SightRadius = Def.SightRadius;

    const FTransformComp     Tf{ GridX, GridY, 0.0f, 0.0f };
    const FHealthArmorComp   Hp{ Def.MaxHp, Def.MaxHp, Def.Armor, 0u, 0u };
    const FSpatialBoundsComp Bounds{ MakeUnitBounds(GridX, GridY, Def.Footprint) };
    const FSelectableComp    Sel{ 0u, {} };

    FLocomotionComp Loco{};
    Loco.BaseType     = Def.Locomotor;
    Loco.SpeedType    = Def.SpeedType;
    Loco.BaseSpeed    = Def.Speed;
    Loco.TurnRate     = Def.TurnRate;
    Loco.GoalX        = GridX;
    Loco.GoalY        = GridY;

    const FPathComp      Path{};
    const FSteeringComp  Steer{ 0.0f, 0.0f, 0.42f };
    const FMissionComp   Mission{};
    const FDockLeaseComp Dock{};

    if (Def.bIsHarvester)
    {
        const FHarvesterComp Harv{
            0.0f,
            (Def.MaxCargo > 0.0f) ? Def.MaxCargo : 400.0f,
            (Def.GatherRate > 0.0f) ? Def.GatherRate : 90.0f,
            0u, {}
        };
        Writer.CreateEntity(Id, Tf, Hp, Bounds, Sel, Loco, Path, Steer, Mission, Dock, Harv);
    }
    else if (Def.PrimaryWeapon != KInvalidHandle || Def.SecondaryWeapon != KInvalidHandle)
    {
        FWeaponRuntimeComp Wep{};
        Wep.PrimaryWeapon   = Def.PrimaryWeapon;
        Wep.SecondaryWeapon = Def.SecondaryWeapon;
        Wep.TurretTurnRate  = Def.TurretTurnRate;
        Wep.bHasTurret      = Def.bHasTurret ? 1u : 0u;
        const FVeterancyComp Vet{};
        Writer.CreateEntity(Id, Tf, Hp, Bounds, Sel, Loco, Path, Steer, Mission, Dock, Wep, Vet);
    }
    else
    {
        Writer.CreateEntity(Id, Tf, Hp, Bounds, Sel, Loco, Path, Steer, Mission, Dock);
    }
}

/// @brief Recomputes faction power, tech prerequisites, and population counts deterministically.
inline void RecomputeEconomyFromRegistry(
    Maho::IECSRegistry& Registry,
    const IRTSCatalogModule& Catalog,
    IFactionEconomyModule& Economy)
{
    Economy.BeginTechAndPowerRecompute();
    Registry.Query().ForEach(
        [&](Maho::FEntity E, const FIdentityComp& Id, const FHealthArmorComp& Hp)
        {
            if (Hp.bDead != 0u || Hp.Current <= 0.0f) { return; }
            const FArchetypeDef* Def = Catalog.GetArchetype(Id.Archetype);
            if (Def == nullptr) { return; }
            bool bPowerEnabled = true;
            if (const auto* Bld = Registry.GetComponentConst<FBuildingRuntimeComp>(E))
            {
                bPowerEnabled = (Bld->bPowerEnabled != 0u);
            }
            Economy.AccumulateEntity(Id.FactionId, *Def, bPowerEnabled);
        });
    Economy.FinalizePowerBalance();
}

/// @brief Recomputes per-faction fog-of-war visibility pass.
inline void RecomputeFogFromRegistry(
    Maho::IECSRegistry& Registry,
    IFogShroudModule& Fog)
{
    Fog.BeginVisibilityPass();
    Registry.Query().ForEach(
        [&](Maho::FEntity, const FIdentityComp& Id, const FTransformComp& Tf, const FHealthArmorComp& Hp)
        {
            if (Hp.bDead != 0u || Hp.Current <= 0.0f) { return; }
            Fog.StampVision(Id.FactionId, Tf.GridX, Tf.GridY, Id.SightRadius);
        });
}

/// @brief Grants XP to an attacking unit's `FVeterancyComp` and promotes Rookie -> Veteran -> Elite.
inline void AwardVeterancyXp(
    Maho::IECSRegistry& Registry,
    Maho::FEntity Killer,
    float XpGain,
    ISimEventBusModule* EventBus)
{
    if (!Killer.IsValid() || !Registry.IsAlive(Killer) || XpGain <= 0.0f) { return; }
    auto* Vet = Registry.GetComponent<FVeterancyComp>(Killer);
    if (Vet == nullptr) { return; }

    Vet->Xp += XpGain;
    if (Vet->KillCount < 255u) { ++Vet->KillCount; }

    const std::uint8_t OldRank = Vet->Rank;
    if (Vet->Xp >= 400.0f)
    {
        Vet->Rank       = 2u; // Elite
        Vet->DamageMult = 1.45f;
        Vet->RofMult    = 1.30f;
        Vet->ArmorMult  = 0.75f;
    }
    else if (Vet->Xp >= 150.0f)
    {
        Vet->Rank       = 1u; // Veteran
        Vet->DamageMult = 1.20f;
        Vet->RofMult    = 1.15f;
        Vet->ArmorMult  = 0.90f;
    }

    if (Vet->Rank > OldRank && EventBus != nullptr)
    {
        const auto* Id = Registry.GetComponentConst<FIdentityComp>(Killer);
        const auto* Tf = Registry.GetComponentConst<FTransformComp>(Killer);
        EventBus->PushEvent(ERTSSimEventType::UnitPromoted,
            Id != nullptr ? Id->FactionId : 0u,
            Tf != nullptr ? Tf->GridX : 0.0f,
            Tf != nullptr ? Tf->GridY : 0.0f,
            Killer, Maho::KInvalidEntity,
            Id != nullptr ? Id->Archetype : KInvalidHandle,
            static_cast<float>(Vet->Rank));
    }
}

/// @brief Applies a `FWarheadDef` detonation at `(ImpactX, ImpactY)` with `Verses[Armor]` and splash falloff.
inline void ApplyWarheadDetonation(
    Maho::IECSRegistry& Registry,
    const IRTSCatalogModule& Catalog,
    const IFactionEconomyModule& Economy,
    ISimEventBusModule* EventBus,
    Maho::FEntity SourceEntity,
    std::uint8_t SourceFaction,
    Maho::FEntity DirectTarget,
    float ImpactX,
    float ImpactY,
    float BaseDamage,
    FWarheadHandle WarheadHandle)
{
    const FWarheadDef* Wh = Catalog.GetWarhead(WarheadHandle);
    if (Wh == nullptr || BaseDamage <= 0.0f) { return; }

    auto DamageOne = [&](Maho::FEntity Target, float FalloffFactor)
    {
        if (!Target.IsValid() || !Registry.IsAlive(Target)) { return; }
        const auto* TId = Registry.GetComponentConst<FIdentityComp>(Target);
        auto* THp       = Registry.GetComponent<FHealthArmorComp>(Target);
        const auto* TTf = Registry.GetComponentConst<FTransformComp>(Target);
        if (TId == nullptr || THp == nullptr || THp->bDead != 0u || THp->Current <= 0.0f) { return; }

        if (!Wh->bFriendlyFire && Economy.AreAllies(SourceFaction, TId->FactionId))
        {
            return;
        }

        const float Verses = Catalog.GetWarheadVerses(WarheadHandle, THp->Armor);
        float ArmorMult    = 1.0f;
        if (const auto* TargetVet = Registry.GetComponentConst<FVeterancyComp>(Target))
        {
            ArmorMult = TargetVet->ArmorMult;
        }
        const float FinalDamage = BaseDamage * Verses * FalloffFactor * ArmorMult;
        if (FinalDamage <= 0.0f) { return; }

        THp->Current -= FinalDamage;
        if (EventBus != nullptr)
        {
            const float Tx = TTf != nullptr ? TTf->GridX : ImpactX;
            const float Ty = TTf != nullptr ? TTf->GridY : ImpactY;
            EventBus->PushEvent(ERTSSimEventType::EntityDamaged, TId->FactionId,
                Tx, Ty, SourceEntity, Target, TId->Archetype, FinalDamage);
            if (TId->bBuilding != 0u)
            {
                EventBus->PushEvent(ERTSSimEventType::BaseUnderAttack, TId->FactionId,
                    Tx, Ty, SourceEntity, Target, TId->Archetype, FinalDamage);
            }
        }

        if (THp->Current <= 0.0f)
        {
            THp->Current = 0.0f;
            THp->bDead   = 1u;
            if (const FArchetypeDef* DeadDef = Catalog.GetArchetype(TId->Archetype))
            {
                AwardVeterancyXp(Registry, SourceEntity, DeadDef->XpValue, EventBus);
            }
        }
    };

    if (Wh->SplashRadius <= 0.01f)
    {
        DamageOne(DirectTarget, 1.0f);
        return;
    }

    // Collect splash candidates deterministically first to avoid mutating while iterating.
    struct FSplashHit
    {
        Maho::FEntity Entity;
        float         Falloff;
    };
    std::vector<FSplashHit> Hits;
    const float R2 = Wh->SplashRadius * Wh->SplashRadius;

    Registry.Query().ForEach(
        [&](Maho::FEntity E, const FTransformComp& Tf, const FHealthArmorComp& Hp)
        {
            if (Hp.bDead != 0u || Hp.Current <= 0.0f) { return; }
            if (E == DirectTarget)
            {
                Hits.push_back(FSplashHit{ E, 1.0f });
                return;
            }
            const float Dx = Tf.GridX - ImpactX;
            const float Dy = Tf.GridY - ImpactY;
            const float D2 = Dx * Dx + Dy * Dy;
            if (D2 <= R2)
            {
                const float Dist = std::sqrt(D2);
                const float T    = std::clamp(Dist / Wh->SplashRadius, 0.0f, 1.0f);
                const float Fall = 1.0f - T * (1.0f - Wh->SplashMinFactor);
                Hits.push_back(FSplashHit{ E, Fall });
            }
        });

    std::sort(Hits.begin(), Hits.end(),
        [](const FSplashHit& A, const FSplashHit& B) noexcept { return A.Entity < B.Entity; });

    for (const FSplashHit& Hit : Hits)
    {
        DamageOne(Hit.Entity, Hit.Falloff);
    }
}

[[nodiscard]] inline Maho::FEntity FindEntityAtGrid(
    const Maho::IECSRegistry& Registry,
    float GridX,
    float GridY,
    std::uint8_t FilterFaction = 0xFFu) noexcept
{
    Maho::FEntity Best = Maho::KInvalidEntity;
    float BestDistSq   = 1.45f * 1.45f;
    Registry.Query().ForEach(
        [&](Maho::FEntity E, const FIdentityComp& Id, const FTransformComp& Tf, const FHealthArmorComp& Hp)
        {
            if (Hp.bDead != 0u || Hp.Current <= 0.0f) { return; }
            if (FilterFaction != 0xFFu && Id.FactionId != FilterFaction) { return; }
            const float Dx = Tf.GridX - GridX;
            const float Dy = Tf.GridY - GridY;
            const float D2 = Dx * Dx + Dy * Dy;
            const float R  = (Id.bBuilding != 0u) ? 1.45f : 0.90f;
            if (D2 <= R * R && D2 < BestDistSq)
            {
                BestDistSq = D2;
                Best       = E;
            }
        });
    return Best;
}

} // namespace Detail

// ── Feature 1: World Bootstrap, Skirmish Spawn, Power/Tech Balance & Production (Order 5) ────────

class FRTSWorldBootstrapFeature final : public Maho::IGameplayFeature
{
public:
    explicit FRTSWorldBootstrapFeature(bool bInSpawnDefaultSkirmish = true) noexcept
        : bSpawnDefaultSkirmish(bInSpawnDefaultSkirmish)
    {
    }

    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.WorldBootstrap"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 5; }

    bool OnAttach(const Maho::FGameplayContext& Ctx) override
    {
        if (Ctx.Registry == nullptr) { return false; }

        // Lazily materialize ONLY the submodules required by the active simulation.
        // Note: `IAIDirectorModule` is intentionally NOT required here -> zero cost in no-AI modes!
        auto* Catalog  = Ctx.Require<IRTSCatalogModule>();
        auto* MapGrid  = Ctx.Require<IMapGridModule>();
        auto* Fog      = Ctx.Require<IFogShroudModule>();
        auto* Economy  = Ctx.Require<IFactionEconomyModule>();
        auto* EventBus = Ctx.Require<ISimEventBusModule>();
        auto* Cmds     = Ctx.Require<ICommandStreamModule>();
        auto* EcbMod   = Ctx.Require<FRTSLifecycleEcbModule>();
        if (!Catalog || !Catalog->IsBaked() || !MapGrid || !Fog || !Economy || !EventBus || !Cmds || !EcbMod)
        {
            return false;
        }

        PrevLowPowerMask = 0u;

        if (bSpawnDefaultSkirmish)
        {
            auto SpawnKey = [&](std::string_view Key, std::uint8_t Faction, float X, float Y)
            {
                const FArchetypeHandle H = Catalog->FindArchetypeByKey(Key);
                if (H != KInvalidHandle)
                {
                    (void)Detail::SpawnFromCatalog(*Ctx.Registry, *Catalog, MapGrid, H, Faction, X, Y);
                }
            };

            // Player base (Faction 0)
            SpawnKey("construction_yard", 0u,  6.0f,  6.0f);
            SpawnKey("power_plant",       0u,  9.0f,  5.5f);
            SpawnKey("ore_refinery",      0u,  8.5f,  8.5f);
            SpawnKey("war_factory",       0u,  5.5f,  9.5f);

            // Player initial forces
            SpawnKey("harvester",  0u, 10.5f,  7.5f);
            SpawnKey("light_tank", 0u,  9.0f, 11.5f);
            SpawnKey("light_tank", 0u, 10.5f, 11.5f);
            SpawnKey("infantry",   0u,  8.5f, 12.8f);
            SpawnKey("infantry",   0u,  9.5f, 12.8f);

            // Enemy outpost (Faction 1) across the river
            SpawnKey("construction_yard", 1u, 24.5f, 24.5f);
            SpawnKey("power_plant",       1u, 21.5f, 24.5f);
            SpawnKey("light_tank",        1u, 19.0f, 20.0f);
            SpawnKey("light_tank",        1u, 20.5f, 19.0f);
            SpawnKey("infantry",          1u, 18.0f, 21.0f);
        }

        // Prime economy prerequisites & initial fog so frame 0 commands and rendering see valid state.
        Detail::RecomputeEconomyFromRegistry(*Ctx.Registry, *Catalog, *Economy);
        Detail::RecomputeFogFromRegistry(*Ctx.Registry, *Fog);
        return true;
    }

    void OnFixedTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Registry == nullptr) { return; }
        auto* Catalog  = Ctx.TryGet<IRTSCatalogModule>();
        auto* MapGrid  = Ctx.TryGet<IMapGridModule>();
        auto* Economy  = Ctx.TryGet<IFactionEconomyModule>();
        auto* EventBus = Ctx.TryGet<ISimEventBusModule>();
        auto* EcbMod   = Ctx.TryGet<FRTSLifecycleEcbModule>();
        if (!Catalog || !MapGrid || !Economy || !EventBus || !EcbMod) { return; }

        EventBus->AdvanceTick();
        Detail::RecomputeEconomyFromRegistry(*Ctx.Registry, *Catalog, *Economy);

        auto* FrameInput = static_cast<FRTSGameplayFrameInput*>(Ctx.UserFrameData);
        const float BaseDt = static_cast<float>(Ctx.StepDeltaTime);

        for (std::uint8_t FId = 0u; FId < Economy->GetFactionCount(); ++FId)
        {
            FFactionRuntimeState* St = Economy->GetFactionMutable(FId);
            if (St == nullptr) { continue; }

            // Low-power rising-edge warning event.
            const std::uint8_t Bit = static_cast<std::uint8_t>(1u << FId);
            if (St->bLowPower && ((PrevLowPowerMask & Bit) == 0u))
            {
                EventBus->PushEvent(ERTSSimEventType::LowPowerWarning, FId);
            }
            if (St->bLowPower) { PrevLowPowerMask |= Bit; }
            else               { PrevLowPowerMask &= static_cast<std::uint8_t>(~Bit); }

            // Streaming production queue tick.
            FProductionQueueComp& Q = St->BuildQueue;
            if (Q.ActiveArchetype == KInvalidHandle || Q.bPaused != 0u || Q.DurationSec <= 0.0f)
            {
                continue;
            }
            const FArchetypeDef* Def = Catalog->GetArchetype(Q.ActiveArchetype);
            if (Def == nullptr)
            {
                Q = FProductionQueueComp{};
                continue;
            }

            const float Dt = BaseDt * St->PowerEfficiency;
            const std::int32_t StepDrain = (std::max)(1,
                static_cast<std::int32_t>(std::round(static_cast<float>(Q.TotalCost) * (Dt / Q.DurationSec))));
            const std::int32_t ActualDrain = (std::min)(StepDrain, Q.RemainingCost);

            if (St->Credits >= ActualDrain)
            {
                St->Credits     -= ActualDrain;
                Q.RemainingCost -= ActualDrain;
                Q.ElapsedSec    += Dt;

                if (Q.ElapsedSec >= Q.DurationSec && Q.RemainingCost <= 0)
                {
                    const std::uint32_t Seq = St->SpawnSerial++;
                    float SpawnX = (FId == 0u ? 7.5f : 22.0f) + static_cast<float>(Seq % 4u) * 1.15f;
                    float SpawnY = (FId == 0u ? 11.5f : 21.0f) + static_cast<float>((Seq / 4u) % 3u) * 1.15f;

                    if (Def->bBuilding)
                    {
                        SpawnX = (FId == 0u ? 4.0f : 25.0f) + static_cast<float>(Seq % 3u) * 2.5f;
                        SpawnY = (FId == 0u ? 13.0f : 18.0f) + static_cast<float>((Seq / 3u) % 2u) * 2.5f;
                        (void)Detail::SpawnFromCatalog(*Ctx.Registry, *Catalog, MapGrid, Def->Handle, FId, SpawnX, SpawnY);
                    }
                    else
                    {
                        auto Writer = EcbMod->GetBuffer().AsParallelWriter(0u);
                        Detail::QueueMobileUnitSpawnViaEcb(Writer, *Def, FId, SpawnX, SpawnY);
                    }

                    EventBus->PushEvent(ERTSSimEventType::ProductionCompleted, FId,
                        SpawnX, SpawnY, Maho::KInvalidEntity, Maho::KInvalidEntity, Def->Handle);
                    Q = FProductionQueueComp{};
                    if (FrameInput != nullptr && FId == 0u) { FrameInput->bBuiltEvent = true; }
                }
            }
        }
    }

private:
    bool         bSpawnDefaultSkirmish = true;
    std::uint8_t PrevLowPowerMask      = 0u;
};

// ── Feature 2: Layer 4 -> Layer 3 Unified Command Ingest & Selection (Order 10) ──────────────────

class FRTSCommandIngestFeature final : public Maho::IGameplayFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.CommandIngest"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 10; }

    /// @brief Host frame translation: UI selection + converting host frame inputs into `FRTSCommand`s.
    void OnTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Registry == nullptr || Ctx.UserFrameData == nullptr) { return; }
        auto* Input   = static_cast<FRTSGameplayFrameInput*>(Ctx.UserFrameData);
        auto* Catalog = Ctx.TryGet<IRTSCatalogModule>();
        auto* MapGrid = Ctx.TryGet<IMapGridModule>();
        auto* Economy = Ctx.TryGet<IFactionEconomyModule>();
        auto* Cmds    = Ctx.TryGet<ICommandStreamModule>();
        if (!Catalog || !MapGrid || !Economy || !Cmds) { return; }

        // 1. Sidebar build button -> BuildStart command.
        if (Input->BuildRequest != ERTSBuildRequest::None)
        {
            const FArchetypeHandle Arch = Catalog->FindArchetypeByBuildRequest(Input->BuildRequest);
            if (Arch != KInvalidHandle)
            {
                FRTSCommand Cmd{};
                Cmd.FactionId = 0u;
                Cmd.OpCode    = ERTSCommandOp::BuildStart;
                Cmd.Source    = ERTSCommandSource::Player;
                Cmd.Archetype = Arch;
                Cmds->Enqueue(std::move(Cmd));
            }
        }

        // 2. Single-click local UI selection.
        if (Input->bLeftClickSelect)
        {
            const Maho::FEntity Picked = Detail::FindEntityAtGrid(*Ctx.Registry, Input->ClickGridX, Input->ClickGridY, 0u);
            Ctx.Registry->Query().ForEach(
                [&](Maho::FEntity E, FSelectableComp& Sel)
                {
                    Sel.bSelected = (E == Picked) ? 1u : 0u;
                });
        }

        // 3. Drag box local UI selection (mobile friendly units).
        if (Input->bBoxSelectCommit)
        {
            Ctx.Registry->Query().ForEach(
                [&](Maho::FEntity, const FIdentityComp& Id, const FTransformComp& Tf, FSelectableComp& Sel)
                {
                    if (Id.FactionId != 0u || Id.bBuilding != 0u)
                    {
                        Sel.bSelected = 0u;
                        return;
                    }
                    const FScreenPoint Sp = Input->Camera.GridToScreen(Tf.GridX, Tf.GridY);
                    const bool bInside    = (Sp.X >= Input->BoxMinScreenX && Sp.X <= Input->BoxMaxScreenX
                        && Sp.Y >= Input->BoxMinScreenY && Sp.Y <= Input->BoxMaxScreenY);
                    Sel.bSelected = bInside ? 1u : 0u;
                });
        }

        // 4. Right-click tactical order -> resolve via `WhatAction` and enqueue standard `FRTSCommand`.
        if (Input->bRightClickMove)
        {
            const Maho::FEntity HoverEntity = Detail::FindEntityAtGrid(*Ctx.Registry, Input->OrderGridX, Input->OrderGridY);
            FWhatActionQuery Q{};
            Q.ActingFaction = 0u;
            Q.HoverGridX    = Input->OrderGridX;
            Q.HoverGridY    = Input->OrderGridY;
            Q.HoverEntity   = HoverEntity;
            const ERTSCursorAction Action = ResolveWhatAction(*Ctx.Registry, *Catalog, *MapGrid, *Economy, Q);

            std::vector<Maho::FEntity> Selected;
            Ctx.Registry->Query().ForEach(
                [&](Maho::FEntity E, const FIdentityComp& Id, const FSelectableComp& Sel)
                {
                    if (Id.FactionId == 0u && Id.bBuilding == 0u && Sel.bSelected != 0u)
                    {
                        Selected.push_back(E);
                    }
                });

            if (!Selected.empty() && Action != ERTSCursorAction::NoMove && Action != ERTSCursorAction::None)
            {
                FRTSCommand Cmd{};
                Cmd.FactionId    = 0u;
                Cmd.Source       = ERTSCommandSource::Player;
                Cmd.bQueueShift  = Input->bShiftQueue ? 1u : 0u;
                Cmd.TargetX      = Input->OrderGridX;
                Cmd.TargetY      = Input->OrderGridY;
                Cmd.TargetEntity = HoverEntity;
                Cmd.Targets      = std::move(Selected);

                switch (Action)
                {
                case ERTSCursorAction::Attack:     Cmd.OpCode = ERTSCommandOp::AttackTarget; break;
                case ERTSCursorAction::AttackMove: Cmd.OpCode = ERTSCommandOp::AttackMove;   break;
                case ERTSCursorAction::Harvest:    Cmd.OpCode = ERTSCommandOp::Harvest;      break;
                case ERTSCursorAction::Move:
                case ERTSCursorAction::EnterDock:
                default:                           Cmd.OpCode = ERTSCommandOp::Move;         break;
                }
                Cmds->Enqueue(std::move(Cmd));
                Input->bMovedEvent = true;
            }
        }
    }

    /// @brief Deterministic simulation tick: drains Layer 4 `ICommandStreamModule` and applies every command.
    void OnFixedTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Registry == nullptr) { return; }
        auto* Catalog  = Ctx.TryGet<IRTSCatalogModule>();
        auto* MapGrid  = Ctx.TryGet<IMapGridModule>();
        auto* Economy  = Ctx.TryGet<IFactionEconomyModule>();
        auto* EventBus = Ctx.TryGet<ISimEventBusModule>();
        auto* Cmds     = Ctx.TryGet<ICommandStreamModule>();
        if (!Catalog || !MapGrid || !Economy || !EventBus || !Cmds) { return; }

        DueCommands.clear();
        Cmds->DrainDueCommands(EventBus->GetSimTick(), DueCommands);
        if (DueCommands.empty()) { return; }

        for (const FRTSCommand& Cmd : DueCommands)
        {
            ExecuteCommand(*Ctx.Registry, *Catalog, *MapGrid, *Economy, *EventBus, Cmd);
        }
    }

private:
    static void AssignOrderToEntity(
        Maho::IECSRegistry& Registry,
        Maho::FEntity E,
        const FRTSOrder& Order,
        bool bQueueShift)
    {
        auto* Mission = Registry.GetComponent<FMissionComp>(E);
        if (Mission == nullptr) { return; }
        Mission->bHoldPosition = 0u;

        if (bQueueShift && Mission->Active.Type != ERTSOrderType::Idle)
        {
            (void)Mission->Queue.Push(Order);
            return;
        }
        Mission->Queue.Clear();
        Mission->Active = Order;

        if (auto* Loco = Registry.GetComponent<FLocomotionComp>(E))
        {
            if (Order.Type == ERTSOrderType::Move || Order.Type == ERTSOrderType::AttackMove
                || Order.Type == ERTSOrderType::Patrol || Order.Type == ERTSOrderType::Harvest)
            {
                Loco->GoalX        = Order.TargetX;
                Loco->GoalY        = Order.TargetY;
                Loco->bHasMoveGoal = 1u;
            }
            else if (Order.Type == ERTSOrderType::Stop || Order.Type == ERTSOrderType::Hold)
            {
                Loco->bHasMoveGoal = 0u;
            }
        }
    }

    static void ExecuteCommand(
        Maho::IECSRegistry& Registry,
        const IRTSCatalogModule& Catalog,
        IMapGridModule& MapGrid,
        IFactionEconomyModule& Economy,
        ISimEventBusModule& EventBus,
        const FRTSCommand& Cmd)
    {
        auto FilterOwned = [&](bool bAllowBuildings) -> std::vector<Maho::FEntity>
        {
            std::vector<Maho::FEntity> Out;
            for (Maho::FEntity E : Cmd.Targets)
            {
                if (!E.IsValid() || !Registry.IsAlive(E)) { continue; }
                const auto* Id = Registry.GetComponentConst<FIdentityComp>(E);
                const auto* Hp = Registry.GetComponentConst<FHealthArmorComp>(E);
                if (Id == nullptr || Hp == nullptr || Hp->bDead != 0u) { continue; }
                if (Id->FactionId != Cmd.FactionId) { continue; }
                if (!bAllowBuildings && Id->bBuilding != 0u) { continue; }
                Out.push_back(E);
            }
            return Out;
        };

        switch (Cmd.OpCode)
        {
        case ERTSCommandOp::Move:
        case ERTSCommandOp::AttackMove:
        case ERTSCommandOp::Patrol:
        case ERTSCommandOp::Harvest:
        {
            const auto Actors = FilterOwned(false);
            const std::size_t Count = Actors.size();
            if (Count == 0u) { return; }
            const std::size_t Side = (Count > 1u)
                ? static_cast<std::size_t>(std::ceil(std::sqrt(double(Count))))
                : 1u;
            const ERTSOrderType OrdType = (Cmd.OpCode == ERTSCommandOp::AttackMove) ? ERTSOrderType::AttackMove
                                        : (Cmd.OpCode == ERTSCommandOp::Patrol)     ? ERTSOrderType::Patrol
                                        : (Cmd.OpCode == ERTSCommandOp::Harvest)    ? ERTSOrderType::Harvest
                                                                                    : ERTSOrderType::Move;

            for (std::size_t I = 0u; I < Count; ++I)
            {
                const float RowOff = (static_cast<float>(I / Side) - 0.5f * static_cast<float>(Side - 1u)) * 1.15f;
                const float ColOff = (static_cast<float>(I % Side) - 0.5f * static_cast<float>(Side - 1u)) * 1.15f;
                FRTSOrder Ord{};
                Ord.Type    = OrdType;
                Ord.TargetX = std::clamp(Cmd.TargetX + ColOff, 1.0f, float(MapGrid.GetCols() - 2u));
                Ord.TargetY = std::clamp(Cmd.TargetY + RowOff, 1.0f, float(MapGrid.GetRows() - 2u));
                if (const auto* Tf = Registry.GetComponentConst<FTransformComp>(Actors[I]))
                {
                    Ord.PatrolOriginX = Tf->GridX;
                    Ord.PatrolOriginY = Tf->GridY;
                }
                AssignOrderToEntity(Registry, Actors[I], Ord, Cmd.bQueueShift != 0u);
            }
            EventBus.PushEvent(ERTSSimEventType::UnitOrdered, Cmd.FactionId, Cmd.TargetX, Cmd.TargetY);
            break;
        }
        case ERTSCommandOp::AttackTarget:
        {
            if (!Cmd.TargetEntity.IsValid() || !Registry.IsAlive(Cmd.TargetEntity)) { return; }
            const auto Actors = FilterOwned(false);
            for (Maho::FEntity E : Actors)
            {
                FRTSOrder Ord{};
                Ord.Type         = ERTSOrderType::AttackTarget;
                Ord.TargetEntity = Cmd.TargetEntity;
                Ord.TargetX      = Cmd.TargetX;
                Ord.TargetY      = Cmd.TargetY;
                AssignOrderToEntity(Registry, E, Ord, Cmd.bQueueShift != 0u);
            }
            if (!Actors.empty())
            {
                EventBus.PushEvent(ERTSSimEventType::UnitOrdered, Cmd.FactionId, Cmd.TargetX, Cmd.TargetY,
                    Actors.front(), Cmd.TargetEntity);
            }
            break;
        }
        case ERTSCommandOp::Stop:
        {
            for (Maho::FEntity E : FilterOwned(false))
            {
                FRTSOrder Ord{};
                Ord.Type = ERTSOrderType::Idle;
                AssignOrderToEntity(Registry, E, Ord, false);
                if (auto* Wep = Registry.GetComponent<FWeaponRuntimeComp>(E))
                {
                    Wep->LockedTarget = Maho::KInvalidEntity;
                }
            }
            break;
        }
        case ERTSCommandOp::Hold:
        {
            for (Maho::FEntity E : FilterOwned(false))
            {
                if (auto* Mission = Registry.GetComponent<FMissionComp>(E))
                {
                    Mission->Queue.Clear();
                    Mission->Active.Type   = ERTSOrderType::Hold;
                    Mission->bHoldPosition = 1u;
                }
                if (auto* Loco = Registry.GetComponent<FLocomotionComp>(E))
                {
                    Loco->bHasMoveGoal = 0u;
                }
            }
            break;
        }
        case ERTSCommandOp::BuildStart:
        {
            if (Economy.StartProduction(Cmd.FactionId, Cmd.Archetype, Catalog))
            {
                EventBus.PushEvent(ERTSSimEventType::ProductionStarted, Cmd.FactionId,
                    0.0f, 0.0f, Maho::KInvalidEntity, Maho::KInvalidEntity, Cmd.Archetype);
            }
            break;
        }
        case ERTSCommandOp::BuildCancel:
        {
            (void)Economy.CancelProduction(Cmd.FactionId);
            break;
        }
        case ERTSCommandOp::PlaceBuilding:
        {
            const FArchetypeDef* Def = Catalog.GetArchetype(Cmd.Archetype);
            if (Def == nullptr || !Def->bBuilding) { return; }
            const auto Ox = static_cast<std::uint32_t>(std::max(0.0f, std::floor(Cmd.TargetX)));
            const auto Oy = static_cast<std::uint32_t>(std::max(0.0f, std::floor(Cmd.TargetY)));
            if (!MapGrid.CanPlaceBuilding(Ox, Oy, Def->Footprint, Catalog)) { return; }
            const float Cx = static_cast<float>(Ox) + 0.5f * static_cast<float>(Def->Footprint);
            const float Cy = static_cast<float>(Oy) + 0.5f * static_cast<float>(Def->Footprint);
            (void)Detail::SpawnFromCatalog(Registry, Catalog, &MapGrid, Def->Handle, Cmd.FactionId, Cx, Cy);
            EventBus.PushEvent(ERTSSimEventType::ProductionCompleted, Cmd.FactionId, Cx, Cy,
                Maho::KInvalidEntity, Maho::KInvalidEntity, Def->Handle);
            break;
        }
        case ERTSCommandOp::SetRally:
        {
            for (Maho::FEntity E : FilterOwned(true))
            {
                if (auto* Bld = Registry.GetComponent<FBuildingRuntimeComp>(E))
                {
                    Bld->RallyX = std::clamp(Cmd.TargetX, 1.0f, float(MapGrid.GetCols() - 2u));
                    Bld->RallyY = std::clamp(Cmd.TargetY, 1.0f, float(MapGrid.GetRows() - 2u));
                }
            }
            break;
        }
        case ERTSCommandOp::Sell:
        {
            FFactionRuntimeState* St = Economy.GetFactionMutable(Cmd.FactionId);
            for (Maho::FEntity E : FilterOwned(true))
            {
                const auto* Id = Registry.GetComponentConst<FIdentityComp>(E);
                auto* Hp       = Registry.GetComponent<FHealthArmorComp>(E);
                const auto* Tf = Registry.GetComponentConst<FTransformComp>(E);
                if (Id == nullptr || Id->bBuilding == 0u || Hp == nullptr) { continue; }
                if (const FArchetypeDef* Def = Catalog.GetArchetype(Id->Archetype); Def && St)
                {
                    St->Credits += Def->Cost / 2;
                }
                Hp->Current = 0.0f;
                Hp->bDead   = 1u;
                EventBus.PushEvent(ERTSSimEventType::BuildingSold, Cmd.FactionId,
                    Tf ? Tf->GridX : 0.0f, Tf ? Tf->GridY : 0.0f, E, Maho::KInvalidEntity, Id->Archetype);
            }
            break;
        }
        case ERTSCommandOp::TogglePower:
        {
            for (Maho::FEntity E : FilterOwned(true))
            {
                if (auto* Bld = Registry.GetComponent<FBuildingRuntimeComp>(E))
                {
                    Bld->bPowerEnabled = (Bld->bPowerEnabled != 0u) ? 0u : 1u;
                }
            }
            break;
        }
        case ERTSCommandOp::ControlGroupAssign:
        {
            if (Cmd.ControlGroupSlot >= 10u) { return; }
            const std::uint16_t Bit = static_cast<std::uint16_t>(1u << Cmd.ControlGroupSlot);
            Registry.Query().ForEach(
                [&](Maho::FEntity, FIdentityComp& Id)
                {
                    if (Id.FactionId == Cmd.FactionId) { Id.ControlMask &= static_cast<std::uint16_t>(~Bit); }
                });
            for (Maho::FEntity E : FilterOwned(true))
            {
                if (auto* Id = Registry.GetComponent<FIdentityComp>(E))
                {
                    Id->ControlMask |= Bit;
                }
            }
            break;
        }
        case ERTSCommandOp::ControlGroupRecall:
        {
            if (Cmd.ControlGroupSlot >= 10u) { return; }
            const std::uint16_t Bit = static_cast<std::uint16_t>(1u << Cmd.ControlGroupSlot);
            Registry.Query().ForEach(
                [&](Maho::FEntity, const FIdentityComp& Id, FSelectableComp& Sel)
                {
                    if (Id.FactionId == Cmd.FactionId)
                    {
                        Sel.bSelected = ((Id.ControlMask & Bit) != 0u) ? 1u : 0u;
                    }
                });
            break;
        }
        case ERTSCommandOp::None:
        default:
            break;
        }
    }

    std::vector<FRTSCommand> DueCommands;
};

// ── Feature 3: Locomotion, Shift-Queue, Harvester Dock Lease & Sparse BVH Sync (Order 30) ────────

class FRTSLocomotionFeature final : public Maho::IGameplayFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.Locomotion"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 30; }

    bool OnAttach(const Maho::FGameplayContext& Ctx) override
    {
        if (Ctx.Registry != nullptr && Ctx.SpatialIndex != nullptr)
        {
            SpatialBridge.Bind(*Ctx.Registry, *Ctx.SpatialIndex);
        }
        return true;
    }

    void OnFixedTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Registry == nullptr) { return; }
        auto* Catalog = Ctx.TryGet<IRTSCatalogModule>();
        auto* MapGrid = Ctx.TryGet<IMapGridModule>();
        auto* Economy = Ctx.TryGet<IFactionEconomyModule>();
        if (!Catalog || !MapGrid || !Economy) { return; }

        const float Dt = static_cast<float>(Ctx.StepDeltaTime);

        // 1. Harvester ore-gathering loop using `FDockLeaseComp` (`FEntity` refinery handle).
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity, const FIdentityComp& Id, const FTransformComp& Tf,
                FLocomotionComp& Loco, FHarvesterComp& Harv, FDockLeaseComp& Dock)
            {
                if (Loco.bHasMoveGoal != 0u) { return; }

                // Resolve or validate refinery dock lease via live `FEntity` handle.
                if (!Dock.Partner.IsValid() || !Ctx.Registry->IsAlive(Dock.Partner))
                {
                    Dock.Partner = Maho::KInvalidEntity;
                    Dock.State   = 0u;
                    float BestD2 = 1e9f;
                    Ctx.Registry->Query().ForEach(
                        [&](Maho::FEntity RefE, const FIdentityComp& RefId, const FTransformComp& RefTf,
                            const FBuildingRuntimeComp& Bld, const FHealthArmorComp& RefHp)
                        {
                            if (RefId.FactionId != Id.FactionId || Bld.bIsRefinery == 0u || RefHp.bDead != 0u) { return; }
                            const float Dx = RefTf.GridX - Tf.GridX;
                            const float Dy = RefTf.GridY - Tf.GridY;
                            const float D2 = Dx * Dx + Dy * Dy;
                            if (D2 < BestD2)
                            {
                                BestD2       = D2;
                                Dock.Partner = RefE;
                            }
                        });
                }

                const float OreX = (Id.FactionId == 0u) ? 13.0f : 18.0f;
                const float OreY = (Id.FactionId == 0u) ?  6.5f : 24.5f;

                if (Harv.bReturning == 0u)
                {
                    const float Dx = OreX - Tf.GridX;
                    const float Dy = OreY - Tf.GridY;
                    if (Dx * Dx + Dy * Dy > 0.7f)
                    {
                        Loco.GoalX        = OreX;
                        Loco.GoalY        = OreY;
                        Loco.bHasMoveGoal = 1u;
                        Dock.State        = 0u;
                    }
                    else
                    {
                        const auto Req = static_cast<std::int32_t>(std::max(1.0f, std::round(Harv.GatherRate * Dt)));
                        const std::int32_t Mined = MapGrid->HarvestOreAt(Tf.GridX, Tf.GridY, Req);
                        Harv.Cargo += (Mined > 0) ? static_cast<float>(Mined) : (Harv.GatherRate * Dt * 0.5f);
                        if (Harv.Cargo >= Harv.MaxCargo)
                        {
                            Harv.Cargo      = Harv.MaxCargo;
                            Harv.bReturning = 1u;
                        }
                    }
                }
                else if (Dock.Partner.IsValid() && Ctx.Registry->IsAlive(Dock.Partner))
                {
                    const auto* RefTf = Ctx.Registry->GetComponentConst<FTransformComp>(Dock.Partner);
                    if (RefTf != nullptr)
                    {
                        const float TargetX = RefTf->GridX + 1.5f;
                        const float TargetY = RefTf->GridY;
                        const float Dx      = TargetX - Tf.GridX;
                        const float Dy      = TargetY - Tf.GridY;
                        if (Dx * Dx + Dy * Dy > 1.0f)
                        {
                            Loco.GoalX        = TargetX;
                            Loco.GoalY        = TargetY;
                            Loco.bHasMoveGoal = 1u;
                            Dock.State        = 1u; // Approaching
                        }
                        else
                        {
                            Dock.State = 3u; // Unloading
                            if (FFactionRuntimeState* FSt = Economy->GetFactionMutable(Id.FactionId))
                            {
                                FSt->Credits += static_cast<std::int32_t>(Harv.Cargo);
                            }
                            Harv.Cargo      = 0.0f;
                            Harv.bReturning = 0u;
                            Dock.State      = 0u;
                        }
                    }
                }
            });

        // 2. Mission state machine & Shift-queued order progression (mobile Archetypes only).
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity E, const FTransformComp& Tf, FMissionComp& Mission, FLocomotionComp& Loco)
            {
                if (Mission.Active.Type == ERTSOrderType::AttackTarget)
                {
                    const Maho::FEntity T = Mission.Active.TargetEntity;
                    if (!T.IsValid() || !Ctx.Registry->IsAlive(T))
                    {
                        Mission.Active.Type = ERTSOrderType::Idle;
                        Loco.bHasMoveGoal   = 0u;
                    }
                    else if (const auto* TTf = Ctx.Registry->GetComponentConst<FTransformComp>(T))
                    {
                        float DesiredRange = 4.0f;
                        if (const auto* Wep = Ctx.Registry->GetComponentConst<FWeaponRuntimeComp>(E))
                        {
                            if (const FWeaponDef* WDef = Catalog->GetWeapon(Wep->PrimaryWeapon))
                            {
                                DesiredRange = WDef->Range * 0.88f;
                            }
                        }
                        const float Dx = TTf->GridX - Tf.GridX;
                        const float Dy = TTf->GridY - Tf.GridY;
                        if (Dx * Dx + Dy * Dy > DesiredRange * DesiredRange && Mission.bHoldPosition == 0u)
                        {
                            Loco.GoalX        = TTf->GridX;
                            Loco.GoalY        = TTf->GridY;
                            Loco.bHasMoveGoal = 1u;
                        }
                        else
                        {
                            Loco.bHasMoveGoal = 0u;
                        }
                    }
                }

                if (Loco.bHasMoveGoal == 0u && Mission.Active.Type != ERTSOrderType::Hold
                    && Mission.Active.Type != ERTSOrderType::AttackTarget)
                {
                    if (Mission.Active.Type == ERTSOrderType::Patrol)
                    {
                        std::swap(Mission.Active.TargetX, Mission.Active.PatrolOriginX);
                        std::swap(Mission.Active.TargetY, Mission.Active.PatrolOriginY);
                        Loco.GoalX        = Mission.Active.TargetX;
                        Loco.GoalY        = Mission.Active.TargetY;
                        Loco.bHasMoveGoal = 1u;
                    }
                    else if (!Mission.Queue.Empty())
                    {
                        Mission.Active = *Mission.Queue.Front();
                        (void)Mission.Queue.Pop();
                        if (Mission.Active.Type == ERTSOrderType::Move
                            || Mission.Active.Type == ERTSOrderType::AttackMove
                            || Mission.Active.Type == ERTSOrderType::Patrol
                            || Mission.Active.Type == ERTSOrderType::Harvest)
                        {
                            Loco.GoalX        = Mission.Active.TargetX;
                            Loco.GoalY        = Mission.Active.TargetY;
                            Loco.bHasMoveGoal = 1u;
                        }
                    }
                    else
                    {
                        Mission.Active.Type = ERTSOrderType::Idle;
                    }
                }
            });

        // 3. Advance mobile locomotion using `terrain.lua` `LandType x SpeedType` matrix.
        //    Static buildings do NOT possess `FLocomotionComp`, so their Archetype chunks are
        //    NEVER touched; moreover, `FSpatialBoundsComp` is updated via `GetComponent<FSpatialBoundsComp>`
        //    ONLY for entities that actually moved so completely idle mobile chunks stay clean too!
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity E, const FIdentityComp& Id, FTransformComp& Tf,
                FLocomotionComp& Loco, FSteeringComp& Steer)
            {
                if (Loco.OverrideTimerSec > 0.0f)
                {
                    Loco.OverrideTimerSec = (std::max)(0.0f, Loco.OverrideTimerSec - Dt);
                    if (Loco.OverrideTimerSec <= 0.0f) { Loco.OverrideType = ERTSLocomotorType::None; }
                }

                if (Loco.bHasMoveGoal == 0u)
                {
                    Steer.VelX = 0.0f;
                    Steer.VelY = 0.0f;
                    return;
                }

                const float Dx   = Loco.GoalX - Tf.GridX;
                const float Dy   = Loco.GoalY - Tf.GridY;
                const float Dist = std::sqrt(Dx * Dx + Dy * Dy);

                const ERTSSpeedType EffectiveSpeedType =
                    (Loco.OverrideType == ERTSLocomotorType::Fly)   ? ERTSSpeedType::Air
                  : (Loco.OverrideType == ERTSLocomotorType::Hover) ? ERTSSpeedType::Hover
                                                                    : Loco.SpeedType;

                const float CurMult = (std::max)(0.25f,
                    MapGrid->GetPassSpeedMultiplier(Tf.GridX, Tf.GridY, EffectiveSpeedType, *Catalog));
                const float Step = Loco.BaseSpeed * CurMult * Dt;

                bool bMoved = false;
                if (Dist <= Step || Dist < 1e-3f)
                {
                    if (MapGrid->IsPassable(Loco.GoalX, Loco.GoalY, EffectiveSpeedType, *Catalog))
                    {
                        Tf.GridX = Loco.GoalX;
                        Tf.GridY = Loco.GoalY;
                        bMoved   = true;
                    }
                    Loco.bHasMoveGoal = 0u;
                    Steer.VelX        = 0.0f;
                    Steer.VelY        = 0.0f;
                }
                else
                {
                    const float DirX   = Dx / Dist;
                    const float DirY   = Dy / Dist;
                    const float NextX  = Tf.GridX + DirX * Step;
                    const float NextY  = Tf.GridY + DirY * Step;
                    const float TargetYaw = std::atan2(Dy, Dx);
                    Tf.Facing = Detail::StepAngleToward(Tf.Facing, TargetYaw, Loco.TurnRate * Dt);

                    if (MapGrid->IsPassable(NextX, NextY, EffectiveSpeedType, *Catalog))
                    {
                        Tf.GridX   = NextX;
                        Tf.GridY   = NextY;
                        Steer.VelX = DirX * Loco.BaseSpeed * CurMult;
                        Steer.VelY = DirY * Loco.BaseSpeed * CurMult;
                        bMoved     = true;
                    }
                    else if (MapGrid->IsPassable(NextX, Tf.GridY, EffectiveSpeedType, *Catalog))
                    {
                        Tf.GridX = NextX;
                        bMoved   = true;
                    }
                    else if (MapGrid->IsPassable(Tf.GridX, NextY, EffectiveSpeedType, *Catalog))
                    {
                        Tf.GridY = NextY;
                        bMoved   = true;
                    }
                    else
                    {
                        Loco.bHasMoveGoal = 0u;
                        Steer.VelX        = 0.0f;
                        Steer.VelY        = 0.0f;
                    }
                }

                if (bMoved)
                {
                    if (auto* BoundsComp = Ctx.Registry->GetComponent<FSpatialBoundsComp>(E))
                    {
                        BoundsComp->Bounds = Detail::MakeUnitBounds(Tf.GridX, Tf.GridY, Id.Footprint);
                    }
                }
            });

        // 4. Sparse incremental BVH sync (skips static building chunks automatically via M1 T1.2!).
        SpatialBridge.SyncFromRegistry(
            [](const FSpatialBoundsComp& B) noexcept { return B.Bounds; });
    }

    void OnDetach(const Maho::FGameplayContext&) noexcept override
    {
        SpatialBridge.Unbind();
    }

    [[nodiscard]] const Maho::TSpatialSyncBridge<FSpatialBoundsComp>& GetSpatialBridge() const noexcept
    {
        return SpatialBridge;
    }

private:
    Maho::TSpatialSyncBridge<FSpatialBoundsComp> SpatialBridge;
};

// ── Feature 4: Three-Tier Combat (`Weapon -> Projectile -> Warhead[Verses]`) & Veterancy (Order 50)

class FRTSCombatFeature final : public Maho::IGameplayFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.Combat"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 50; }

    void OnFixedTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Registry == nullptr) { return; }
        auto* Catalog  = Ctx.TryGet<IRTSCatalogModule>();
        auto* Economy  = Ctx.TryGet<IFactionEconomyModule>();
        auto* EventBus = Ctx.TryGet<ISimEventBusModule>();
        auto* EcbMod   = Ctx.TryGet<FRTSLifecycleEcbModule>();
        if (!Catalog || !Economy || !EventBus || !EcbMod) { return; }

        auto* FrameInput = static_cast<FRTSGameplayFrameInput*>(Ctx.UserFrameData);
        const float Dt   = static_cast<float>(Ctx.StepDeltaTime);

        EventBus->DecayTraces(Dt);
        auto Writer = EcbMod->GetBuffer().AsParallelWriter(0u);

        // 1. Advance in-flight Ballistic / Missile projectiles and detonate Warheads on impact.
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity ProjE, FTransformComp& Tf, FProjectileComp& Proj)
            {
                Proj.LifetimeSec += Dt;

                // Homing missiles track moving target entities.
                const FProjectileDef* PDef = Catalog->GetProjectile(Proj.ProjectileDef);
                if (PDef != nullptr && PDef->bHoming && Proj.TargetEntity.IsValid()
                    && Ctx.Registry->IsAlive(Proj.TargetEntity))
                {
                    if (const auto* TTf = Ctx.Registry->GetComponentConst<FTransformComp>(Proj.TargetEntity))
                    {
                        Proj.TargetX = TTf->GridX;
                        Proj.TargetY = TTf->GridY;
                    }
                }

                const float StepProgress = (Proj.Speed * Dt) / (std::max)(Proj.TotalDistance, 0.05f);
                Proj.Progress += StepProgress;
                const float T  = std::clamp(Proj.Progress, 0.0f, 1.0f);

                const float PrevX = Tf.GridX;
                const float PrevY = Tf.GridY;
                Tf.GridX  = Proj.OriginX + (Proj.TargetX - Proj.OriginX) * T;
                Tf.GridY  = Proj.OriginY + (Proj.TargetY - Proj.OriginY) * T;
                Tf.Height = Proj.ArcHeight * 4.0f * T * (1.0f - T);
                Tf.Facing = std::atan2(Proj.TargetY - Proj.OriginY, Proj.TargetX - Proj.OriginX);

                // Emit short live flight streak for rendering.
                EventBus->PushTrace(FRTSProjectileTrace{
                    PrevX, PrevY, Tf.GridX, Tf.GridY, 0.85f, Proj.SourceFaction, Proj.Kind });

                if (Proj.Progress >= 1.0f || Proj.LifetimeSec >= 10.0f)
                {
                    Detail::ApplyWarheadDetonation(*Ctx.Registry, *Catalog, *Economy, EventBus,
                        Proj.SourceEntity, Proj.SourceFaction, Proj.TargetEntity,
                        Proj.TargetX, Proj.TargetY, Proj.Damage, Proj.WarheadDef);
                    Writer.DestroyEntity(ProjE);
                }
            });

        // 2. Build deterministic target snapshot list.
        struct FTargetSnap
        {
            Maho::FEntity Entity;
            std::uint8_t  FactionId;
            float         X;
            float         Y;
        };
        std::vector<FTargetSnap> Targets;
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity E, const FIdentityComp& Id, const FTransformComp& Tf, const FHealthArmorComp& Hp)
            {
                if (Hp.bDead == 0u && Hp.Current > 0.0f)
                {
                    Targets.push_back(FTargetSnap{ E, Id.FactionId, Tf.GridX, Tf.GridY });
                }
            });
        std::sort(Targets.begin(), Targets.end(),
            [](const FTargetSnap& A, const FTargetSnap& B) noexcept { return A.Entity < B.Entity; });

        // 3. Acquire targets, rotate independent turrets, and fire Primary/Secondary weapons.
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity Attacker, const FIdentityComp& Id, FTransformComp& Tf,
                const FHealthArmorComp& Hp, FWeaponRuntimeComp& Wep)
            {
                if (Hp.bDead != 0u || Hp.Current <= 0.0f) { return; }

                // Disabled/low-power defense structures hold fire.
                if (const auto* Bld = Ctx.Registry->GetComponentConst<FBuildingRuntimeComp>(Attacker))
                {
                    if (Bld->bPowerEnabled == 0u) { return; }
                    if (const auto* FSt = Economy->GetFaction(Id.FactionId); FSt && FSt->bLowPower && Bld->PowerDelta < 0)
                    {
                        return;
                    }
                }

                float RofMult = 1.0f;
                float DmgMult = 1.0f;
                if (const auto* Vet = Ctx.Registry->GetComponentConst<FVeterancyComp>(Attacker))
                {
                    RofMult = Vet->RofMult;
                    DmgMult = Vet->DamageMult;
                }

                if (Wep.PrimaryCooldown > 0.0f)
                {
                    Wep.PrimaryCooldown = (std::max)(0.0f, Wep.PrimaryCooldown - Dt * RofMult);
                }
                if (Wep.SecondaryCooldown > 0.0f)
                {
                    Wep.SecondaryCooldown = (std::max)(0.0f, Wep.SecondaryCooldown - Dt * RofMult);
                }

                // Select ready weapon slot (Primary preferred, fallback to Secondary).
                FWeaponHandle ChosenHandle = KInvalidHandle;
                bool bUsingPrimary = true;
                if (Wep.PrimaryWeapon != KInvalidHandle && Wep.PrimaryCooldown <= 0.0f)
                {
                    ChosenHandle  = Wep.PrimaryWeapon;
                    bUsingPrimary = true;
                }
                else if (Wep.SecondaryWeapon != KInvalidHandle && Wep.SecondaryCooldown <= 0.0f)
                {
                    ChosenHandle  = Wep.SecondaryWeapon;
                    bUsingPrimary = false;
                }

                const FWeaponDef* TrackWep = Catalog->GetWeapon(
                    ChosenHandle != KInvalidHandle ? ChosenHandle : Wep.PrimaryWeapon);
                if (TrackWep == nullptr) { return; }

                // Honor explicit AttackTarget order if alive & hostile, else acquire nearest hostile in range.
                Maho::FEntity Target = Maho::KInvalidEntity;
                float TargetX = 0.0f;
                float TargetY = 0.0f;

                if (const auto* Mission = Ctx.Registry->GetComponentConst<FMissionComp>(Attacker))
                {
                    if (Mission->Active.Type == ERTSOrderType::AttackTarget
                        && Mission->Active.TargetEntity.IsValid()
                        && Ctx.Registry->IsAlive(Mission->Active.TargetEntity))
                    {
                        const auto* TId = Ctx.Registry->GetComponentConst<FIdentityComp>(Mission->Active.TargetEntity);
                        const auto* THp = Ctx.Registry->GetComponentConst<FHealthArmorComp>(Mission->Active.TargetEntity);
                        const auto* TTf = Ctx.Registry->GetComponentConst<FTransformComp>(Mission->Active.TargetEntity);
                        if (TId && THp && TTf && THp->bDead == 0u && Economy->AreHostile(Id.FactionId, TId->FactionId))
                        {
                            const float Dx = TTf->GridX - Tf.GridX;
                            const float Dy = TTf->GridY - Tf.GridY;
                            const float D2 = Dx * Dx + Dy * Dy;
                            if (D2 <= TrackWep->Range * TrackWep->Range && D2 >= TrackWep->MinRange * TrackWep->MinRange)
                            {
                                Target  = Mission->Active.TargetEntity;
                                TargetX = TTf->GridX;
                                TargetY = TTf->GridY;
                            }
                        }
                    }
                }

                if (!Target.IsValid())
                {
                    float BestDistSq = TrackWep->Range * TrackWep->Range;
                    const float MinD2 = TrackWep->MinRange * TrackWep->MinRange;
                    for (const FTargetSnap& Cand : Targets)
                    {
                        if (!Economy->AreHostile(Id.FactionId, Cand.FactionId)) { continue; }
                        const float Dx = Cand.X - Tf.GridX;
                        const float Dy = Cand.Y - Tf.GridY;
                        const float D2 = Dx * Dx + Dy * Dy;
                        if (D2 >= MinD2 && D2 <= BestDistSq)
                        {
                            BestDistSq = D2;
                            Target     = Cand.Entity;
                            TargetX    = Cand.X;
                            TargetY    = Cand.Y;
                        }
                    }
                }

                Wep.LockedTarget = Target;
                if (!Target.IsValid()) { return; }

                const float AimAngle = std::atan2(TargetY - Tf.GridY, TargetX - Tf.GridX);
                if (Wep.bHasTurret != 0u)
                {
                    Wep.TurretFacing = Detail::StepAngleToward(Wep.TurretFacing, AimAngle, Wep.TurretTurnRate * Dt);
                    if (std::fabs(Detail::WrapAngle(AimAngle - Wep.TurretFacing)) > 0.35f)
                    {
                        return; // Wait for independent turret to finish slewing onto target.
                    }
                }
                else
                {
                    Tf.Facing        = AimAngle;
                    Wep.TurretFacing = AimAngle;
                }

                if (ChosenHandle == KInvalidHandle) { return; }
                const FWeaponDef* WDef     = Catalog->GetWeapon(ChosenHandle);
                const FProjectileDef* PDef = (WDef != nullptr) ? Catalog->GetProjectile(WDef->Projectile) : nullptr;
                if (WDef == nullptr || PDef == nullptr) { return; }

                if (bUsingPrimary) { Wep.PrimaryCooldown   = WDef->RofSec; }
                else               { Wep.SecondaryCooldown = WDef->RofSec; }

                const float EffDamage = WDef->Damage * DmgMult;
                EventBus->PushEvent(ERTSSimEventType::WeaponFired, Id.FactionId,
                    Tf.GridX, Tf.GridY, Attacker, Target, Id.Archetype, EffDamage);
                if (FrameInput != nullptr) { FrameInput->bFiredEvent = true; }

                if (PDef->Kind == ERTSProjectileKind::Hitscan || PDef->Kind == ERTSProjectileKind::Beam)
                {
                    Detail::ApplyWarheadDetonation(*Ctx.Registry, *Catalog, *Economy, EventBus,
                        Attacker, Id.FactionId, Target, TargetX, TargetY, EffDamage, WDef->Warhead);
                    EventBus->PushTrace(FRTSProjectileTrace{
                        Tf.GridX, Tf.GridY, TargetX, TargetY, 1.0f, Id.FactionId, PDef->Kind });
                }
                else
                {
                    // Spawn real in-flight Ballistic / Missile entity via ECB (flushed deterministically at Order 60).
                    FProjectileComp Proj{};
                    Proj.ProjectileDef = PDef->Handle;
                    Proj.WarheadDef    = WDef->Warhead;
                    Proj.SourceEntity  = Attacker;
                    Proj.TargetEntity  = Target;
                    Proj.SourceFaction = Id.FactionId;
                    Proj.Kind          = PDef->Kind;
                    Proj.Damage        = EffDamage;
                    Proj.OriginX       = Tf.GridX;
                    Proj.OriginY       = Tf.GridY;
                    Proj.TargetX       = TargetX;
                    Proj.TargetY       = TargetY;
                    Proj.Speed         = PDef->Speed;
                    Proj.Progress      = 0.0f;
                    Proj.TotalDistance = (std::max)(0.1f, std::hypot(TargetX - Tf.GridX, TargetY - Tf.GridY));
                    Proj.ArcHeight     = PDef->ArcHeight;
                    Proj.LifetimeSec   = 0.0f;

                    Writer.CreateEntity(
                        FTransformComp{ Tf.GridX, Tf.GridY, 0.2f, AimAngle },
                        Proj);
                }
            });
    }
};

// ── Feature 5: Deterministic ECB Flush, Death Cleanup & Fog of War (Order 60) ────────────────────

class FRTSLifecycleFlushFeature final : public Maho::IGameplayFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.LifecycleFlush"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 60; }

    void OnFixedTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Registry == nullptr) { return; }
        auto* MapGrid  = Ctx.TryGet<IMapGridModule>();
        auto* Fog      = Ctx.TryGet<IFogShroudModule>();
        auto* EventBus = Ctx.TryGet<ISimEventBusModule>();
        auto* EcbMod   = Ctx.TryGet<FRTSLifecycleEcbModule>();
        if (!MapGrid || !Fog || !EventBus || !EcbMod) { return; }

        auto Writer = EcbMod->GetBuffer().AsParallelWriter(0u);

        // 1. Gather all casualties deterministically and queue destruction into the shared ECB.
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity E, const FIdentityComp& Id, const FTransformComp& Tf, const FHealthArmorComp& Hp)
            {
                if (Hp.Current > 0.0f && Hp.bDead == 0u) { return; }
                if (Id.bBuilding != 0u)
                {
                    MapGrid->SetBuildingOccupancy(Tf.GridX, Tf.GridY, Id.Footprint, E, false);
                }
                EventBus->PushEvent(ERTSSimEventType::EntityDestroyed, Id.FactionId,
                    Tf.GridX, Tf.GridY, E, Maho::KInvalidEntity, Id.Archetype);
                Writer.DestroyEntity(E);
            });

        // 2. Deterministic single-point ECB playback (all spawns & destructions commit here).
        if (!EcbMod->GetBuffer().Empty())
        {
            Ctx.Registry->Playback(EcbMod->GetBuffer());
            EcbMod->GetBuffer().Clear();
        }

        // 3. Recompute per-faction Fog of War visibility pass.
        Detail::RecomputeFogFromRegistry(*Ctx.Registry, *Fog);
    }
};

// ── Feature 6: Read-Only Render Packet Extraction (Order 90, Strict Sim / Render Split) ──────────

class FRTSRenderExtractFeature final : public Maho::IGameplayFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.RenderExtract"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 90; }

    void OnTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Registry == nullptr || Ctx.UserFrameData == nullptr) { return; }
        auto* Input    = static_cast<FRTSGameplayFrameInput*>(Ctx.UserFrameData);
        auto* Packet   = Input->OutRenderPacket;
        auto* Catalog  = Ctx.TryGet<IRTSCatalogModule>();
        auto* MapGrid  = Ctx.TryGet<IMapGridModule>();
        auto* Fog      = Ctx.TryGet<IFogShroudModule>();
        auto* Economy  = Ctx.TryGet<IFactionEconomyModule>();
        auto* EventBus = Ctx.TryGet<ISimEventBusModule>();
        if (!Packet || !Catalog || !MapGrid || !Fog || !Economy || !EventBus) { return; }

        Packet->Camera  = Input->Camera;
        Packet->MapCols = MapGrid->GetCols();
        Packet->MapRows = MapGrid->GetRows();
        MapGrid->CopyTerrainTiles(Packet->Tiles);
        Fog->CopyFactionFogMask(0u, Packet->FogMask);
        Packet->Traces    = EventBus->GetTraces();
        Packet->BoxSelect = Input->LiveBoxSelect;
        Packet->SimTick   = EventBus->GetSimTick();

        if (const FFactionRuntimeState* P0 = Economy->GetFaction(0u))
        {
            Packet->Credits       = P0->Credits;
            Packet->PowerProduced = P0->PowerProduced;
            Packet->PowerConsumed = P0->PowerConsumed;
            if (P0->BuildQueue.ActiveArchetype != KInvalidHandle && P0->BuildQueue.DurationSec > 0.0f)
            {
                Packet->BuildProgress = std::clamp(P0->BuildQueue.ElapsedSec / P0->BuildQueue.DurationSec, 0.0f, 1.0f);
                const FArchetypeDef* BDef = Catalog->GetArchetype(P0->BuildQueue.ActiveArchetype);
                Packet->ActiveBuildName   = (BDef != nullptr) ? BDef->DisplayName : std::string{};
            }
            else
            {
                Packet->BuildProgress = 0.0f;
                Packet->ActiveBuildName.clear();
            }
        }

        if (Input->HoverGridX >= 0.0f && Input->HoverGridY >= 0.0f)
        {
            FWhatActionQuery Q{};
            Q.ActingFaction = 0u;
            Q.HoverGridX    = Input->HoverGridX;
            Q.HoverGridY    = Input->HoverGridY;
            Q.HoverEntity   = Detail::FindEntityAtGrid(*Ctx.Registry, Input->HoverGridX, Input->HoverGridY);
            Packet->HoverAction = ResolveWhatAction(*Ctx.Registry, *Catalog, *MapGrid, *Economy, Q);
        }
        else
        {
            Packet->HoverAction = ERTSCursorAction::None;
        }

        Packet->SelectedCount   = 0u;
        Packet->PlayerUnitCount = 0u;
        Packet->EnemyUnitCount  = 0u;
        Packet->Entities.clear();

        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity E, const FIdentityComp& Id, const FTransformComp& Tf,
                const FHealthArmorComp& Hp, const FSelectableComp& Sel)
            {
                if (Hp.bDead != 0u || Hp.Current <= 0.0f) { return; }

                if (Id.FactionId == 0u) { ++Packet->PlayerUnitCount; }
                else                    { ++Packet->EnemyUnitCount; }
                if (Sel.bSelected != 0u) { ++Packet->SelectedCount; }

                // Hide enemies under shroud/fog unless tile is actively visible to faction 0.
                if (Id.FactionId != 0u)
                {
                    const auto Cx = static_cast<std::uint32_t>(std::clamp(Tf.GridX, 0.0f, float(Packet->MapCols - 1u)));
                    const auto Cy = static_cast<std::uint32_t>(std::clamp(Tf.GridY, 0.0f, float(Packet->MapRows - 1u)));
                    if (Fog->GetCellState(0u, Cx, Cy) < 2u) { return; }
                }

                FRTSRenderEntityInstance Inst{};
                Inst.Entity       = E;
                Inst.Archetype    = Id.Archetype;
                Inst.Kind         = Id.Kind;
                Inst.FactionId    = Id.FactionId;
                Inst.bBuilding    = (Id.bBuilding != 0u);
                Inst.bSelected    = (Sel.bSelected != 0u);
                Inst.Footprint    = Id.Footprint;
                Inst.GridX        = Tf.GridX;
                Inst.GridY        = Tf.GridY;
                Inst.Facing       = Tf.Facing;
                Inst.TurretFacing = Tf.Facing;
                Inst.HpRatio      = (Hp.Max > 0.0f) ? std::clamp(Hp.Current / Hp.Max, 0.0f, 1.0f) : 1.0f;

                if (const auto* Wep = Ctx.Registry->GetComponentConst<FWeaponRuntimeComp>(E))
                {
                    Inst.bHasTurret   = (Wep->bHasTurret != 0u);
                    Inst.TurretFacing = Wep->TurretFacing;
                }
                if (const auto* Vet = Ctx.Registry->GetComponentConst<FVeterancyComp>(E))
                {
                    Inst.VetRank = Vet->Rank;
                }
                Packet->Entities.push_back(Inst);
            });

        // Painter's depth sort along isometric diagonal `(GridX + GridY)`.
        std::sort(Packet->Entities.begin(), Packet->Entities.end(),
            [](const FRTSRenderEntityInstance& A, const FRTSRenderEntityInstance& B) noexcept
            {
                const float DepthA = A.GridX + A.GridY;
                const float DepthB = B.GridX + B.GridY;
                if (DepthA != DepthB) { return DepthA < DepthB; }
                return A.Entity.Index < B.Entity.Index;
            });
    }
};

} // namespace ClassicRTS
