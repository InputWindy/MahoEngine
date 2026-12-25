// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief ClassicRTS Layer 4 Unified Deterministic Command Gate (`FRTSCommand` + `ICommandStreamModule`
///        + `WhatAction` context cursor resolver).
///
/// Architectural principle:
///   Player input, Skirmish AI, Lua trigger scripts, Replay playback, and Inspect MCP are 100% equal
///   citizens: NONE of them mutate Layer 3 ECS or submodule state directly. Every intent is encoded as
///   an immutable `FRTSCommand` and routed through `ICommandStreamModule` (World-scoped submodule),
///   drained deterministically by `FRTSCommandIngestFeature` (Order 10).
#pragma once

#include "RTSCatalog.h"
#include "RTSSubmodules.h"
#include "RTSTypes.h"

#include <GameplayFramework/GameplaySubmoduleHost.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string_view>
#include <vector>

namespace ClassicRTS
{

inline constexpr std::size_t KMaxCommandTargets = 64u;

enum class ERTSCommandOp : std::uint8_t
{
    None = 0,
    Move,
    AttackMove,
    AttackTarget,
    Patrol,
    Stop,
    Hold,
    Harvest,
    BuildStart,
    BuildCancel,
    PlaceBuilding,
    SetRally,
    Sell,
    TogglePower,
    ControlGroupAssign,
    ControlGroupRecall,
};

enum class ERTSCommandSource : std::uint8_t
{
    Player = 0,
    AI,
    Script,
    Replay,
    Inspect,
};

/// @brief Immutable, deterministic command record injected into Layer 4.
struct FRTSCommand
{
    std::uint64_t     Tick             = 0u; ///< 0 = execute on next simulation tick
    std::uint8_t      FactionId        = 0u;
    ERTSCommandOp     OpCode           = ERTSCommandOp::None;
    ERTSCommandSource Source           = ERTSCommandSource::Player;
    std::uint8_t      bQueueShift      = 0u; ///< 1 = append to `FMissionComp::Queue` instead of replacing
    std::uint8_t      ControlGroupSlot = 0u; ///< 0..9 for ControlGroupAssign / Recall
    std::uint8_t      Pad0             = 0u;
    FArchetypeHandle  Archetype        = KInvalidHandle; ///< For BuildStart / PlaceBuilding
    float             TargetX          = 0.0f;
    float             TargetY          = 0.0f;
    Maho::FEntity     TargetEntity{};
    std::vector<Maho::FEntity> Targets; ///< Acting entity handles (selected units / buildings)
};

/// @brief World-scoped Layer 4 command queue & optional replay recorder.
class ICommandStreamModule : public Maho::IGameplaySubmodule
{
public:
    virtual void Enqueue(FRTSCommand Cmd) = 0;
    virtual void DrainDueCommands(std::uint64_t CurrentTick, std::vector<FRTSCommand>& OutCommands) = 0;
    [[nodiscard]] virtual std::size_t GetPendingCount() const noexcept = 0;

    virtual void SetRecordingEnabled(bool bEnabled) noexcept = 0;
    [[nodiscard]] virtual bool IsRecordingEnabled() const noexcept = 0;
    [[nodiscard]] virtual const std::vector<FRTSCommand>& GetRecordedLog() const noexcept = 0;
    virtual void ClearRecordedLog() noexcept = 0;
};

class FRTSCommandStreamModule final : public ICommandStreamModule
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.CommandStream"; }

    bool OnInit(const Maho::FGameplayContext&) override
    {
        Pending.clear();
        RecordedLog.clear();
        bRecord = false;
        return true;
    }

    void OnShutdown(const Maho::FGameplayContext&) noexcept override
    {
        Pending.clear();
        RecordedLog.clear();
        bRecord = false;
    }

    void Enqueue(FRTSCommand Cmd) override
    {
        if (Cmd.OpCode == ERTSCommandOp::None) { return; }
        if (Cmd.Targets.size() > KMaxCommandTargets)
        {
            Cmd.Targets.resize(KMaxCommandTargets);
        }
        Pending.push_back(std::move(Cmd));
    }

    void DrainDueCommands(std::uint64_t CurrentTick, std::vector<FRTSCommand>& OutCommands) override
    {
        OutCommands.clear();
        if (Pending.empty()) { return; }

        std::vector<FRTSCommand> Deferred;
        for (FRTSCommand& Cmd : Pending)
        {
            if (Cmd.Tick == 0u || Cmd.Tick <= CurrentTick)
            {
                if (Cmd.Tick == 0u) { Cmd.Tick = CurrentTick; }
                if (bRecord) { RecordedLog.push_back(Cmd); }
                OutCommands.push_back(std::move(Cmd));
            }
            else
            {
                Deferred.push_back(std::move(Cmd));
            }
        }
        Pending = std::move(Deferred);

        // Deterministic canonical order within the same tick: (FactionId, OpCode, Source).
        std::stable_sort(OutCommands.begin(), OutCommands.end(),
            [](const FRTSCommand& A, const FRTSCommand& B) noexcept
            {
                if (A.FactionId != B.FactionId) { return A.FactionId < B.FactionId; }
                if (A.OpCode != B.OpCode)       { return static_cast<std::uint8_t>(A.OpCode) < static_cast<std::uint8_t>(B.OpCode); }
                return static_cast<std::uint8_t>(A.Source) < static_cast<std::uint8_t>(B.Source);
            });
    }

    [[nodiscard]] std::size_t GetPendingCount() const noexcept override { return Pending.size(); }

    void SetRecordingEnabled(bool bEnabled) noexcept override { bRecord = bEnabled; }
    [[nodiscard]] bool IsRecordingEnabled() const noexcept override { return bRecord; }
    [[nodiscard]] const std::vector<FRTSCommand>& GetRecordedLog() const noexcept override { return RecordedLog; }
    void ClearRecordedLog() noexcept override { RecordedLog.clear(); }

private:
    std::vector<FRTSCommand> Pending;
    std::vector<FRTSCommand> RecordedLog;
    bool                     bRecord = false;
};

// ── Context Action Resolver (`WhatAction`) ───────────────────────────────────────────────────────

struct FWhatActionQuery
{
    std::uint8_t  ActingFaction = 0u;
    float         HoverGridX    = 0.0f;
    float         HoverGridY    = 0.0f;
    Maho::FEntity HoverEntity{};
    bool          bForceAttackMove = false;
};

/// @brief Resolves right-click / hover context action from selected units & world state without
///        mutating any ECS component (used identically by cursor UI and command translation).
[[nodiscard]] inline ERTSCursorAction ResolveWhatAction(
    const Maho::IECSRegistry& Registry,
    const IRTSCatalogModule& Catalog,
    const IMapGridModule& MapGrid,
    const IFactionEconomyModule& Economy,
    const FWhatActionQuery& Query) noexcept
{
    bool bHasMobileSelected    = false;
    bool bHasArmedSelected     = false;
    bool bHasHarvesterSelected = false;
    bool bHasFactorySelected   = false;
    ERTSSpeedType SampleSpeed  = ERTSSpeedType::Track;

    Registry.Query().ForEach(
        [&](Maho::FEntity E, const FIdentityComp& Id, const FSelectableComp& Sel)
        {
            if (Id.FactionId != Query.ActingFaction || Sel.bSelected == 0u) { return; }
            if (Id.bBuilding != 0u)
            {
                bHasFactorySelected = true;
                return;
            }
            bHasMobileSelected = true;
            if (const auto* Loco = Registry.GetComponentConst<FLocomotionComp>(E))
            {
                SampleSpeed = Loco->SpeedType;
            }
            if (Registry.HasComponent<FWeaponRuntimeComp>(E))
            {
                bHasArmedSelected = true;
            }
            if (Registry.HasComponent<FHarvesterComp>(E))
            {
                bHasHarvesterSelected = true;
            }
        });

    if (!bHasMobileSelected)
    {
        if (bHasFactorySelected) { return ERTSCursorAction::Move; } // Set rally point
        return Query.HoverEntity.IsValid() ? ERTSCursorAction::Select : ERTSCursorAction::None;
    }

    // 1. Hovering an entity.
    if (Query.HoverEntity.IsValid() && Registry.IsAlive(Query.HoverEntity))
    {
        if (const auto* HoverId = Registry.GetComponentConst<FIdentityComp>(Query.HoverEntity))
        {
            if (Economy.AreHostile(Query.ActingFaction, HoverId->FactionId))
            {
                return bHasArmedSelected ? ERTSCursorAction::Attack : ERTSCursorAction::NoMove;
            }
            if (bHasHarvesterSelected && HoverId->bBuilding != 0u)
            {
                if (const auto* Bld = Registry.GetComponentConst<FBuildingRuntimeComp>(Query.HoverEntity))
                {
                    if (Bld->bIsRefinery != 0u) { return ERTSCursorAction::EnterDock; }
                }
            }
        }
    }

    // 2. Hovering terrain cell.
    if (!MapGrid.IsPassable(Query.HoverGridX, Query.HoverGridY, SampleSpeed, Catalog))
    {
        return ERTSCursorAction::NoMove;
    }

    const auto Cx = static_cast<std::uint32_t>(Query.HoverGridX);
    const auto Cy = static_cast<std::uint32_t>(Query.HoverGridY);
    if (const FMapCell* Cell = MapGrid.GetCell(Cx, Cy))
    {
        if (bHasHarvesterSelected && Cell->Terrain == ERTSTileTerrain::Ore && Cell->OreReserve > 0)
        {
            return ERTSCursorAction::Harvest;
        }
    }

    if (Query.bForceAttackMove && bHasArmedSelected)
    {
        return ERTSCursorAction::AttackMove;
    }
    return ERTSCursorAction::Move;
}

} // namespace ClassicRTS
