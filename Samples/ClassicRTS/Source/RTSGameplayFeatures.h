// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief ClassicRTS pluggable `IGameplayFeature` suite running on `FRTSGameplayFramework`.
///
/// Demonstrates the stage-free, DAG-driven Gameplay architecture:
///   - `FRTSWorldStateFeature`    (Order 10): map tiles, fog-of-war grid, economy/power/build queue,
///                                            and initial base/squad spawning.
///   - `FRTSCommandFeature`       (Order 20): left-click / box-select, right-click move formation,
///                                            and sidebar production requests.
///   - `FRTSMovementFeature`      (Order 30): deterministic 30 Hz fixed-step locomotion, harvester
///                                            ore-gathering loop, and `TSpatialSyncBridge` BVH sync.
///   - `FRTSCombatFogFeature`     (Order 40): range acquisition via ECS/SpatialAccel, weapon cooldowns,
///                                            tracer lifetimes, casualty cleanup, and fog-of-war updates.
///   - `FRTSRenderExtractFeature` (Order 90): extracts a depth-sorted, read-only `FRTSRenderPacket`
///                                            for `FRTSRenderFramework` (complete sim/render split).
#pragma once

#include "RTSTypes.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace ClassicRTS
{

/// @brief Shared RTS map, fog, economy, and production state owned by the ClassicRTS match and
///        shared across features via a trivially copyable ECS singleton handle (`FRTSMatchStateRef`).
struct FRTSMatchState
{
    std::uint32_t                    MapCols = KMapCols;
    std::uint32_t                    MapRows = KMapRows;
    std::vector<ERTSTileTerrain>     Tiles;
    std::vector<std::uint8_t>        FogMask;
    std::vector<FRTSProjectileTrace> Traces;

    std::int32_t                     Credits            = 2500;
    std::int32_t                     PowerProduced      = 100;
    std::int32_t                     PowerConsumed      = 40;
    std::uint64_t                    SimTick            = 0u;

    ERTSBuildRequest                 ActiveBuild        = ERTSBuildRequest::None;
    float                            BuildElapsedSec    = 0.0f;
    float                            BuildDurationSec   = 0.0f;
    std::int32_t                     BuildRemainingCost = 0;
    std::uint32_t                    SpawnSerial        = 0u;

    [[nodiscard]] std::size_t CellIndex(std::uint32_t X, std::uint32_t Y) const noexcept
    {
        return static_cast<std::size_t>(Y) * MapCols + X;
    }

    [[nodiscard]] bool IsPassable(float GridX, float GridY) const noexcept
    {
        if (GridX < 0.5f || GridY < 0.5f || GridX >= static_cast<float>(MapCols) - 0.5f
            || GridY >= static_cast<float>(MapRows) - 0.5f)
        {
            return false;
        }
        const auto Cx = static_cast<std::uint32_t>(GridX);
        const auto Cy = static_cast<std::uint32_t>(GridY);
        const std::size_t Idx = CellIndex(Cx, Cy);
        if (Idx >= Tiles.size()) { return false; }
        return Tiles[Idx] != ERTSTileTerrain::Water;
    }
};

/// @brief Trivially-copyable ECS singleton wrapper pointing to the live `FRTSMatchState`.
struct FRTSMatchStateRef
{
    FRTSMatchState* Ptr = nullptr;
};

namespace Detail
{

[[nodiscard]] inline FRTSMatchState* GetMatchState(Maho::IECSRegistry* Registry) noexcept
{
    if (Registry == nullptr) { return nullptr; }
    auto* Ref = Registry->GetSingleton<FRTSMatchStateRef>();
    return (Ref != nullptr) ? Ref->Ptr : nullptr;
}

[[nodiscard]] inline Maho::FAabb3 MakeUnitBounds(float GridX, float GridY, std::uint8_t Footprint) noexcept
{
    const float Half = 0.45f * static_cast<float>(Footprint);
    return Maho::FAabb3{
        Maho::FVec3{ GridX - Half, GridY - Half, 0.0f },
        Maho::FVec3{ GridX + Half, GridY + Half, 1.0f }
    };
}

inline Maho::FEntity SpawnRTSEntity(Maho::IECSRegistry& Registry,
    ERTSUnitKind Kind, std::uint8_t FactionId,
    float GridX, float GridY)
{
    const Maho::FEntity E = Registry.CreateEntity();
    const bool bBuilding = (Kind == ERTSUnitKind::ConstructionYard || Kind == ERTSUnitKind::PowerPlant
        || Kind == ERTSUnitKind::OreRefinery || Kind == ERTSUnitKind::WarFactory);
    const std::uint8_t Footprint = bBuilding ? 2u : 1u;

    (void)Registry.AddComponent<FRTSUnitIdentityComp>(E, FRTSUnitIdentityComp{ Kind, FactionId, bBuilding, Footprint });
    (void)Registry.AddComponent<FRTSGridTransformComp>(E, FRTSGridTransformComp{ GridX, GridY, 0.0f, 0.0f });
    (void)Registry.AddComponent<FRTSSelectionComp>(E, FRTSSelectionComp{ false });
    (void)Registry.AddComponent<FRTSBoundsComp>(E, FRTSBoundsComp{ MakeUnitBounds(GridX, GridY, Footprint) });

    float MaxHp = 120.0f;
    switch (Kind)
    {
    case ERTSUnitKind::ConstructionYard: MaxHp = 600.0f; break;
    case ERTSUnitKind::PowerPlant:       MaxHp = 320.0f; break;
    case ERTSUnitKind::OreRefinery:      MaxHp = 420.0f; break;
    case ERTSUnitKind::WarFactory:       MaxHp = 480.0f; break;
    case ERTSUnitKind::Infantry:         MaxHp = 75.0f;  break;
    case ERTSUnitKind::LightTank:        MaxHp = 180.0f; break;
    case ERTSUnitKind::Harvester:        MaxHp = 260.0f; break;
    }
    (void)Registry.AddComponent<FRTSHealthComp>(E, FRTSHealthComp{ MaxHp, MaxHp });

    if (!bBuilding)
    {
        float Speed = 3.2f;
        if (Kind == ERTSUnitKind::Infantry)  { Speed = 2.6f; }
        if (Kind == ERTSUnitKind::Harvester) { Speed = 2.2f; }
        (void)Registry.AddComponent<FRTSLocomotionComp>(E, FRTSLocomotionComp{ GridX, GridY, Speed, false });
    }

    if (Kind == ERTSUnitKind::Infantry)
    {
        (void)Registry.AddComponent<FRTSWeaponComp>(E, FRTSWeaponComp{ 4.5f, 9.0f, 0.65f, 0.0f });
    }
    else if (Kind == ERTSUnitKind::LightTank)
    {
        (void)Registry.AddComponent<FRTSWeaponComp>(E, FRTSWeaponComp{ 6.0f, 22.0f, 1.15f, 0.0f });
    }

    if (Kind == ERTSUnitKind::Harvester)
    {
        (void)Registry.AddComponent<FRTSHarvesterComp>(E, FRTSHarvesterComp{ 0.0f, 400.0f, false });
    }
    return E;
}

[[nodiscard]] inline std::string_view BuildRequestName(ERTSBuildRequest Req) noexcept
{
    switch (Req)
    {
    case ERTSBuildRequest::PowerPlant: return "Power Plant";
    case ERTSBuildRequest::Infantry:   return "G.I. Squad";
    case ERTSBuildRequest::LightTank:  return "Grizzly Tank";
    case ERTSBuildRequest::Harvester:  return "Ore Miner";
    case ERTSBuildRequest::None:
    default:                           return "";
    }
}

[[nodiscard]] inline std::int32_t BuildRequestCost(ERTSBuildRequest Req) noexcept
{
    switch (Req)
    {
    case ERTSBuildRequest::PowerPlant: return 600;
    case ERTSBuildRequest::Infantry:   return 200;
    case ERTSBuildRequest::LightTank:  return 700;
    case ERTSBuildRequest::Harvester:  return 1000;
    case ERTSBuildRequest::None:
    default:                           return 0;
    }
}

[[nodiscard]] inline float BuildRequestDuration(ERTSBuildRequest Req) noexcept
{
    switch (Req)
    {
    case ERTSBuildRequest::PowerPlant: return 2.5f;
    case ERTSBuildRequest::Infantry:   return 1.2f;
    case ERTSBuildRequest::LightTank:  return 2.4f;
    case ERTSBuildRequest::Harvester:  return 3.0f;
    case ERTSBuildRequest::None:
    default:                           return 0.0f;
    }
}

} // namespace Detail

// ── Feature 1: Map Grid, Initial Forces, Economy & Build Queue ───────────────────────────────────

class FRTSWorldStateFeature final : public Maho::IGameplayFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.WorldState"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 10; }

    bool OnAttach(const Maho::FGameplayContext& Ctx) override
    {
        if (Ctx.Registry == nullptr) { return false; }

        State = FRTSMatchState{};
        State.MapCols = KMapCols;
        State.MapRows = KMapRows;
        State.Tiles.assign(static_cast<std::size_t>(KMapCols) * KMapRows, ERTSTileTerrain::Grass);
        State.FogMask.assign(static_cast<std::size_t>(KMapCols) * KMapRows, 0u);

        // Paint a classic mirrored skirmish map: central river with bridge roads + gold ore patches.
        for (std::uint32_t Y = 0; Y < KMapRows; ++Y)
        {
            for (std::uint32_t X = 0; X < KMapCols; ++X)
            {
                const std::size_t Idx = State.CellIndex(X, Y);
                const std::int32_t Diag = static_cast<std::int32_t>(X) + static_cast<std::int32_t>(Y);
                if (Diag >= 30 && Diag <= 32)
                {
                    if ((X >= 10 && X <= 13) || (X >= 19 && X <= 22))
                    {
                        State.Tiles[Idx] = ERTSTileTerrain::Road;
                    }
                    else
                    {
                        State.Tiles[Idx] = ERTSTileTerrain::Water;
                    }
                }
                const bool bPlayerOre = (X >= 11 && X <= 15 && Y >= 5 && Y <= 8);
                const bool bEnemyOre  = (X >= 16 && X <= 20 && Y >= 23 && Y <= 26);
                if (bPlayerOre || bEnemyOre)
                {
                    State.Tiles[Idx] = ERTSTileTerrain::Ore;
                }
            }
        }

        if (!Ctx.Registry->SetSingleton<FRTSMatchStateRef>(FRTSMatchStateRef{ &State }))
        {
            return false;
        }

        // Spawn Player base (Allied Blue, Faction 0).
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::ConstructionYard, 0u, 6.0f, 6.0f);
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::PowerPlant,       0u, 9.0f, 5.5f);
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::OreRefinery,      0u, 8.5f, 8.5f);
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::WarFactory,       0u, 5.5f, 9.5f);

        // Initial player combat squad + harvester.
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::Harvester, 0u, 10.5f, 7.5f);
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::LightTank, 0u, 9.0f, 11.5f);
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::LightTank, 0u, 10.5f, 11.5f);
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::Infantry,  0u, 8.5f, 12.8f);
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::Infantry,  0u, 9.5f, 12.8f);

        // Spawn Enemy outpost (Soviet Red, Faction 1) across the river.
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::ConstructionYard, 1u, 24.5f, 24.5f);
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::PowerPlant,       1u, 21.5f, 24.5f);
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::LightTank,        1u, 19.0f, 20.0f);
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::LightTank,        1u, 20.5f, 19.0f);
        (void)Detail::SpawnRTSEntity(*Ctx.Registry, ERTSUnitKind::Infantry,         1u, 18.0f, 21.0f);
        return true;
    }

    void OnFixedTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Registry == nullptr) { return; }
        ++State.SimTick;

        // Recompute power balance from live player buildings.
        std::int32_t Produced = 0;
        std::int32_t Consumed = 0;
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity, const FRTSUnitIdentityComp& Id)
            {
                if (Id.FactionId != 0u || !Id.bBuilding) { return; }
                switch (Id.Kind)
                {
                case ERTSUnitKind::ConstructionYard: Produced += 20; break;
                case ERTSUnitKind::PowerPlant:       Produced += 100; break;
                case ERTSUnitKind::OreRefinery:      Consumed += 30; break;
                case ERTSUnitKind::WarFactory:       Consumed += 25; break;
                default: break;
                }
            });
        State.PowerProduced = Produced;
        State.PowerConsumed = Consumed;

        // Advance active build queue with streaming credit drain (classic RTS style).
        auto* FrameInput = static_cast<FRTSGameplayFrameInput*>(Ctx.UserFrameData);
        if (State.ActiveBuild != ERTSBuildRequest::None && State.BuildDurationSec > 0.0f)
        {
            const float PowerFactor      = (State.PowerProduced >= State.PowerConsumed) ? 1.0f : 0.5f;
            const float Dt               = static_cast<float>(Ctx.StepDeltaTime) * PowerFactor;
            const std::int32_t TotalCost = Detail::BuildRequestCost(State.ActiveBuild);
            const std::int32_t StepDrain = (std::max)(1,
                static_cast<std::int32_t>(std::round(static_cast<float>(TotalCost) * (Dt / State.BuildDurationSec))));
            const std::int32_t ActualDrain = (std::min)(StepDrain, State.BuildRemainingCost);

            if (State.Credits >= ActualDrain)
            {
                State.Credits            -= ActualDrain;
                State.BuildRemainingCost -= ActualDrain;
                State.BuildElapsedSec    += Dt;

                if (State.BuildElapsedSec >= State.BuildDurationSec && State.BuildRemainingCost <= 0)
                {
                    const std::uint32_t Seq = State.SpawnSerial++;
                    const float OffsetX     = static_cast<float>(Seq % 4u) * 1.15f;
                    const float OffsetY     = static_cast<float>((Seq / 4u) % 3u) * 1.15f;

                    ERTSUnitKind SpawnKind = ERTSUnitKind::LightTank;
                    float SpawnX = 7.5f + OffsetX;
                    float SpawnY = 11.5f + OffsetY;
                    switch (State.ActiveBuild)
                    {
                    case ERTSBuildRequest::PowerPlant:
                        SpawnKind = ERTSUnitKind::PowerPlant;
                        SpawnX    = 4.0f + static_cast<float>(Seq % 3u) * 2.5f;
                        SpawnY    = 13.0f + static_cast<float>((Seq / 3u) % 2u) * 2.5f;
                        break;
                    case ERTSBuildRequest::Infantry:  SpawnKind = ERTSUnitKind::Infantry;  break;
                    case ERTSBuildRequest::LightTank: SpawnKind = ERTSUnitKind::LightTank; break;
                    case ERTSBuildRequest::Harvester: SpawnKind = ERTSUnitKind::Harvester; break;
                    case ERTSBuildRequest::None:      break;
                    }

                    (void)Detail::SpawnRTSEntity(*Ctx.Registry, SpawnKind, 0u, SpawnX, SpawnY);

                    State.ActiveBuild        = ERTSBuildRequest::None;
                    State.BuildElapsedSec    = 0.0f;
                    State.BuildDurationSec   = 0.0f;
                    State.BuildRemainingCost = 0;
                    if (FrameInput != nullptr) { FrameInput->bBuiltEvent = true; }
                }
            }
        }
    }

    void OnDetach(const Maho::FGameplayContext& Ctx) noexcept override
    {
        if (Ctx.Registry != nullptr)
        {
            (void)Ctx.Registry->RemoveSingleton<FRTSMatchStateRef>();
        }
    }

private:
    FRTSMatchState State{};
};

// ── Feature 2: Selection, Orders & Production Requests ───────────────────────────────────────────

class FRTSCommandFeature final : public Maho::IGameplayFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.Commands"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 20; }

    void OnTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Registry == nullptr || Ctx.UserFrameData == nullptr) { return; }
        auto* Input = static_cast<FRTSGameplayFrameInput*>(Ctx.UserFrameData);
        auto* State = Detail::GetMatchState(Ctx.Registry);
        if (State == nullptr) { return; }

        // 1. Handle sidebar build request.
        if (Input->BuildRequest != ERTSBuildRequest::None && State->ActiveBuild == ERTSBuildRequest::None)
        {
            const std::int32_t Cost = Detail::BuildRequestCost(Input->BuildRequest);
            if (Cost > 0 && State->Credits >= 50)
            {
                State->ActiveBuild        = Input->BuildRequest;
                State->BuildElapsedSec    = 0.0f;
                State->BuildDurationSec   = Detail::BuildRequestDuration(Input->BuildRequest);
                State->BuildRemainingCost = Cost;
            }
        }

        // 2. Single-click selection.
        if (Input->bLeftClickSelect)
        {
            Maho::FEntity Best = Maho::KInvalidEntity;
            float BestDistSq   = 1.25f * 1.25f;

            Ctx.Registry->Query().ForEach(
                [&](Maho::FEntity E, const FRTSUnitIdentityComp& Id, const FRTSGridTransformComp& Tf,
                    FRTSSelectionComp& Sel)
                {
                    Sel.bSelected = false;
                    if (Id.FactionId != 0u) { return; }
                    const float Dx     = Tf.GridX - Input->ClickGridX;
                    const float Dy     = Tf.GridY - Input->ClickGridY;
                    const float DistSq = Dx * Dx + Dy * Dy;
                    const float Radius = Id.bBuilding ? 1.4f : 0.9f;
                    if (DistSq <= Radius * Radius && DistSq < BestDistSq)
                    {
                        BestDistSq = DistSq;
                        Best       = E;
                    }
                });

            if (Best.IsValid())
            {
                if (auto* Sel = Ctx.Registry->GetComponent<FRTSSelectionComp>(Best))
                {
                    Sel->bSelected = true;
                }
            }
        }

        // 3. Drag box selection (screen space against projected entity coordinates).
        if (Input->bBoxSelectCommit)
        {
            Ctx.Registry->Query().ForEach(
                [&](Maho::FEntity, const FRTSUnitIdentityComp& Id, const FRTSGridTransformComp& Tf,
                    FRTSSelectionComp& Sel)
                {
                    if (Id.FactionId != 0u || Id.bBuilding)
                    {
                        Sel.bSelected = false;
                        return;
                    }
                    const FScreenPoint Sp = Input->Camera.GridToScreen(Tf.GridX, Tf.GridY);
                    Sel.bSelected = (Sp.X >= Input->BoxMinScreenX && Sp.X <= Input->BoxMaxScreenX
                        && Sp.Y >= Input->BoxMinScreenY && Sp.Y <= Input->BoxMaxScreenY);
                });
        }

        // 4. Right-click formation move order.
        if (Input->bRightClickMove && State->IsPassable(Input->OrderGridX, Input->OrderGridY))
        {
            std::vector<Maho::FEntity> Selected;
            Ctx.Registry->Query().ForEach(
                [&](Maho::FEntity E, const FRTSUnitIdentityComp& Id, const FRTSSelectionComp& Sel)
                {
                    if (Id.FactionId == 0u && !Id.bBuilding && Sel.bSelected)
                    {
                        Selected.push_back(E);
                    }
                });

            const std::size_t Count = Selected.size();
            const std::size_t Side  = (Count > 1u)
                ? static_cast<std::size_t>(std::ceil(std::sqrt(double(Count))))
                : 1u;
            for (std::size_t I = 0; I < Count; ++I)
            {
                if (auto* Loco = Ctx.Registry->GetComponent<FRTSLocomotionComp>(Selected[I]))
                {
                    const float RowOff = (static_cast<float>(I / Side) - 0.5f * static_cast<float>(Side - 1u)) * 1.15f;
                    const float ColOff = (static_cast<float>(I % Side) - 0.5f * static_cast<float>(Side - 1u)) * 1.15f;
                    Loco->TargetGridX  = std::clamp(Input->OrderGridX + ColOff, 1.0f, float(KMapCols - 2u));
                    Loco->TargetGridY  = std::clamp(Input->OrderGridY + RowOff, 1.0f, float(KMapRows - 2u));
                    Loco->bHasOrder    = true;
                    Input->bMovedEvent = true;
                }
            }
        }
    }
};

// ── Feature 3: Deterministic Movement, Ore Harvesting & BVH Spatial Sync ─────────────────────────

class FRTSMovementFeature final : public Maho::IGameplayFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.Movement"; }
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
        auto* State = Detail::GetMatchState(Ctx.Registry);
        if (State == nullptr) { return; }

        const float Dt = static_cast<float>(Ctx.StepDeltaTime);

        // Automated harvester ore loop (ore patch (13, 6.5) <-> refinery (9, 8.5)).
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity, const FRTSGridTransformComp& Tf, FRTSLocomotionComp& Loco, FRTSHarvesterComp& Harv)
            {
                if (Loco.bHasOrder) { return; }
                const float OreX = 13.0f, OreY = 6.5f;
                const float RefX = 9.0f,  RefY = 8.5f;

                if (!Harv.bReturning)
                {
                    const float Dx = OreX - Tf.GridX;
                    const float Dy = OreY - Tf.GridY;
                    if (Dx * Dx + Dy * Dy > 0.6f)
                    {
                        Loco.TargetGridX = OreX;
                        Loco.TargetGridY = OreY;
                        Loco.bHasOrder   = true;
                    }
                    else
                    {
                        Harv.Cargo += 90.0f * Dt;
                        if (Harv.Cargo >= Harv.MaxCargo)
                        {
                            Harv.Cargo      = Harv.MaxCargo;
                            Harv.bReturning = true;
                        }
                    }
                }
                else
                {
                    const float Dx = RefX - Tf.GridX;
                    const float Dy = RefY - Tf.GridY;
                    if (Dx * Dx + Dy * Dy > 0.8f)
                    {
                        Loco.TargetGridX = RefX;
                        Loco.TargetGridY = RefY;
                        Loco.bHasOrder   = true;
                    }
                    else
                    {
                        State->Credits += static_cast<std::int32_t>(Harv.Cargo);
                        Harv.Cargo      = 0.0f;
                        Harv.bReturning = false;
                    }
                }
            });

        // Advance unit locomotion and update project-owned `FRTSBoundsComp`.
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity, const FRTSUnitIdentityComp& Id, FRTSGridTransformComp& Tf,
                FRTSLocomotionComp& Loco, FRTSBoundsComp& BoundsComp)
            {
                if (!Loco.bHasOrder) { return; }
                const float Dx   = Loco.TargetGridX - Tf.GridX;
                const float Dy   = Loco.TargetGridY - Tf.GridY;
                const float Dist = std::sqrt(Dx * Dx + Dy * Dy);
                const float Step = Loco.SpeedCellsPerSec * Dt;

                if (Dist <= Step || Dist < 1e-3f)
                {
                    if (State->IsPassable(Loco.TargetGridX, Loco.TargetGridY))
                    {
                        Tf.GridX = Loco.TargetGridX;
                        Tf.GridY = Loco.TargetGridY;
                    }
                    Loco.bHasOrder = false;
                }
                else
                {
                    const float NextX = Tf.GridX + (Dx / Dist) * Step;
                    const float NextY = Tf.GridY + (Dy / Dist) * Step;
                    Tf.Facing = std::atan2(Dy, Dx);
                    if (State->IsPassable(NextX, NextY))
                    {
                        Tf.GridX = NextX;
                        Tf.GridY = NextY;
                    }
                    else
                    {
                        if (State->IsPassable(NextX, Tf.GridY))      { Tf.GridX = NextX; }
                        else if (State->IsPassable(Tf.GridX, NextY)) { Tf.GridY = NextY; }
                        else                                         { Loco.bHasOrder = false; }
                    }
                }

                BoundsComp.Bounds = Detail::MakeUnitBounds(Tf.GridX, Tf.GridY, Id.Footprint);
            });

        // Keep `ISpatialIndex` BVH synchronized via the engine's component-agnostic bridge.
        SpatialBridge.SyncFromRegistry(
            [](const FRTSBoundsComp& B) noexcept { return B.Bounds; });
    }

    void OnDetach(const Maho::FGameplayContext&) noexcept override
    {
        SpatialBridge.Unbind();
    }

private:
    Maho::TSpatialSyncBridge<FRTSBoundsComp> SpatialBridge;
};

// ── Feature 4: Combat, Casualties & Fog of War ───────────────────────────────────────────────────

class FRTSCombatFogFeature final : public Maho::IGameplayFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.CombatAndFog"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 40; }

    void OnFixedTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Registry == nullptr) { return; }
        auto* State = Detail::GetMatchState(Ctx.Registry);
        if (State == nullptr) { return; }
        auto* Input    = static_cast<FRTSGameplayFrameInput*>(Ctx.UserFrameData);
        const float Dt = static_cast<float>(Ctx.StepDeltaTime);

        // Decay active projectile traces.
        for (FRTSProjectileTrace& Tr : State->Traces)
        {
            Tr.LifeRatio -= Dt * 3.5f;
        }
        State->Traces.erase(
            std::remove_if(State->Traces.begin(), State->Traces.end(),
                [](const FRTSProjectileTrace& Tr) { return Tr.LifeRatio <= 0.0f; }),
            State->Traces.end());

        // Gather targetable snapshots for combat acquisition.
        struct FTargetSnap
        {
            Maho::FEntity Entity;
            std::uint8_t  FactionId;
            float         X;
            float         Y;
        };
        std::vector<FTargetSnap> Targets;
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity E, const FRTSUnitIdentityComp& Id, const FRTSGridTransformComp& Tf,
                const FRTSHealthComp& Hp)
            {
                if (Hp.Current > 0.0f)
                {
                    Targets.push_back(FTargetSnap{ E, Id.FactionId, Tf.GridX, Tf.GridY });
                }
            });

        // Resolve weapons.
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity, const FRTSUnitIdentityComp& Id, FRTSGridTransformComp& Tf, FRTSWeaponComp& Wep)
            {
                if (Wep.CooldownLeft > 0.0f)
                {
                    Wep.CooldownLeft = (std::max)(0.0f, Wep.CooldownLeft - Dt);
                    return;
                }

                Maho::FEntity BestTarget = Maho::KInvalidEntity;
                float BestDistSq         = Wep.RangeCells * Wep.RangeCells;
                float TargetX = 0.0f, TargetY = 0.0f;
                for (const FTargetSnap& T : Targets)
                {
                    if (T.FactionId == Id.FactionId) { continue; }
                    const float Dx = T.X - Tf.GridX;
                    const float Dy = T.Y - Tf.GridY;
                    const float D2 = Dx * Dx + Dy * Dy;
                    if (D2 <= BestDistSq)
                    {
                        BestDistSq = D2;
                        BestTarget = T.Entity;
                        TargetX    = T.X;
                        TargetY    = T.Y;
                    }
                }

                if (BestTarget.IsValid())
                {
                    if (auto* TargetHp = Ctx.Registry->GetComponent<FRTSHealthComp>(BestTarget))
                    {
                        TargetHp->Current -= Wep.Damage;
                        Wep.CooldownLeft   = Wep.CooldownSec;
                        Tf.Facing          = std::atan2(TargetY - Tf.GridY, TargetX - Tf.GridX);
                        State->Traces.push_back(FRTSProjectileTrace{
                            Tf.GridX, Tf.GridY, TargetX, TargetY, 1.0f, Id.FactionId });
                        if (Input != nullptr) { Input->bFiredEvent = true; }
                    }
                }
            });

        // Destroy dead entities (TSpatialSyncBridge reclaims their BVH proxies via ECS tombstones).
        std::vector<Maho::FEntity> Dead;
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity E, const FRTSHealthComp& Hp)
            {
                if (Hp.Current <= 0.0f) { Dead.push_back(E); }
            });
        for (Maho::FEntity E : Dead)
        {
            (void)Ctx.Registry->DestroyEntity(E);
        }

        // Update player Fog of War (2 -> 1 explored, then stamp sight radius around player forces).
        for (std::uint8_t& Cell : State->FogMask)
        {
            if (Cell == 2u) { Cell = 1u; }
        }
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity, const FRTSUnitIdentityComp& Id, const FRTSGridTransformComp& Tf)
            {
                if (Id.FactionId != 0u) { return; }
                const int Radius = Id.bBuilding ? 7 : 6;
                const int Cx     = static_cast<int>(std::round(Tf.GridX));
                const int Cy     = static_cast<int>(std::round(Tf.GridY));
                for (int Dy = -Radius; Dy <= Radius; ++Dy)
                {
                    for (int Dx = -Radius; Dx <= Radius; ++Dx)
                    {
                        if (Dx * Dx + Dy * Dy > Radius * Radius) { continue; }
                        const int X = Cx + Dx;
                        const int Y = Cy + Dy;
                        if (X >= 0 && Y >= 0 && X < static_cast<int>(State->MapCols)
                            && Y < static_cast<int>(State->MapRows))
                        {
                            State->FogMask[State->CellIndex(static_cast<std::uint32_t>(X),
                                static_cast<std::uint32_t>(Y))] = 2u;
                        }
                    }
                }
            });
    }
};

// ── Feature 5: Read-Only Render Packet Extraction (Gameplay -> Render Bridge) ────────────────────

class FRTSRenderExtractFeature final : public Maho::IGameplayFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.RenderExtract"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 90; }

    void OnTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Registry == nullptr || Ctx.UserFrameData == nullptr) { return; }
        auto* Input  = static_cast<FRTSGameplayFrameInput*>(Ctx.UserFrameData);
        auto* Packet = Input->OutRenderPacket;
        auto* State  = Detail::GetMatchState(Ctx.Registry);
        if (Packet == nullptr || State == nullptr) { return; }

        Packet->Camera          = Input->Camera;
        Packet->MapCols         = State->MapCols;
        Packet->MapRows         = State->MapRows;
        Packet->Tiles           = State->Tiles;
        Packet->FogMask         = State->FogMask;
        Packet->Traces          = State->Traces;
        Packet->BoxSelect       = Input->LiveBoxSelect;
        Packet->Credits         = State->Credits;
        Packet->PowerProduced   = State->PowerProduced;
        Packet->PowerConsumed   = State->PowerConsumed;
        Packet->SimTick         = State->SimTick;
        Packet->SelectedCount   = 0u;
        Packet->PlayerUnitCount = 0u;
        Packet->EnemyUnitCount  = 0u;
        Packet->BuildProgress   = (State->ActiveBuild != ERTSBuildRequest::None && State->BuildDurationSec > 0.0f)
            ? std::clamp(State->BuildElapsedSec / State->BuildDurationSec, 0.0f, 1.0f)
            : 0.0f;
        Packet->ActiveBuildName = std::string(Detail::BuildRequestName(State->ActiveBuild));

        Packet->Entities.clear();
        Ctx.Registry->Query().ForEach(
            [&](Maho::FEntity E, const FRTSUnitIdentityComp& Id, const FRTSGridTransformComp& Tf,
                const FRTSHealthComp& Hp, const FRTSSelectionComp& Sel)
            {
                if (Id.FactionId == 0u) { ++Packet->PlayerUnitCount; }
                else                    { ++Packet->EnemyUnitCount; }
                if (Sel.bSelected)      { ++Packet->SelectedCount; }

                // Hide enemies under shroud/fog unless tile is actively visible.
                if (Id.FactionId != 0u)
                {
                    const auto Cx = static_cast<std::uint32_t>(std::clamp(Tf.GridX, 0.0f, float(State->MapCols - 1u)));
                    const auto Cy = static_cast<std::uint32_t>(std::clamp(Tf.GridY, 0.0f, float(State->MapRows - 1u)));
                    if (State->FogMask[State->CellIndex(Cx, Cy)] < 2u)
                    {
                        return;
                    }
                }

                FRTSRenderEntityInstance Inst{};
                Inst.Entity    = E;
                Inst.Kind      = Id.Kind;
                Inst.FactionId = Id.FactionId;
                Inst.bBuilding = Id.bBuilding;
                Inst.bSelected = Sel.bSelected;
                Inst.Footprint = Id.Footprint;
                Inst.GridX     = Tf.GridX;
                Inst.GridY     = Tf.GridY;
                Inst.Facing    = Tf.Facing;
                Inst.HpRatio   = (Hp.Max > 0.0f) ? std::clamp(Hp.Current / Hp.Max, 0.0f, 1.0f) : 1.0f;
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
