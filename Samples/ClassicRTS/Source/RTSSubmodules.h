// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief ClassicRTS Layer 3 World-Scoped Lazy Submodules (Zero `static` Global Singletons!).
///
/// Replaces the legacy monolithic `FRTSMatchState` / raw-pointer `FRTSMatchStateRef` with 5 cohesive,
/// World-scoped `IGameplaySubmodule` implementations hosted directly inside `TGameplayFramework`:
///   1. `IMapGridModule`        — Terrain grid, elevation, building/unit occupancy, finite ore reserves.
///   2. `IFogShroudModule`      — Per-faction ref-counted sight visibility & explored shroud masks.
///   3. `IFactionEconomyModule` — Per-faction credits, power balance/low-power factor, tech prereqs,
///                                population cap, diplomacy alliance matrix & build queues.
///   4. `ISimEventBusModule`    — One-way `FSimEventRing` (damage/death/build-complete/low-power/under-attack/
///                                promotion/weapon-fire) + deterministic simulation tick counter & tracers.
///   5. `IAIDirectorModule`     — Reserved for M3 data-driven skirmish AI (registered lazily; ZERO heap
///                                allocation or construction when unrequested, e.g. replay/no-AI modes!).
#pragma once

#include "RTSCatalog.h"
#include "RTSTypes.h"

#include <GameplayFramework/GameplaySubmoduleHost.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ClassicRTS
{

// ── 1. IMapGridModule (Terrain, Elevation, Occupancy, Resource Reserves) ─────────────────────────

struct FMapCell
{
    ERTSTileTerrain Terrain          = ERTSTileTerrain::Grass;
    std::int8_t     Elevation        = 0;
    std::uint8_t    bBuildingBlocked = 0u;
    std::uint8_t    UnitOccupants    = 0u;
    std::int32_t    OreReserve       = 0;
    Maho::FEntity   BuildingEntity{};
};

class IMapGridModule : public Maho::IGameplaySubmodule
{
public:
    virtual void Reset(std::uint32_t Cols, std::uint32_t Rows, const IRTSCatalogModule* Catalog) = 0;
    [[nodiscard]] virtual std::uint32_t GetCols() const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t GetRows() const noexcept = 0;
    [[nodiscard]] virtual bool InBounds(std::int32_t X, std::int32_t Y) const noexcept = 0;
    [[nodiscard]] virtual const FMapCell* GetCell(std::uint32_t X, std::uint32_t Y) const noexcept = 0;
    [[nodiscard]] virtual FMapCell* GetCellMutable(std::uint32_t X, std::uint32_t Y) noexcept = 0;

    [[nodiscard]] virtual float GetPassSpeedMultiplier(float GridX, float GridY,
        ERTSSpeedType SpeedType, const IRTSCatalogModule& Catalog) const noexcept = 0;
    [[nodiscard]] virtual bool IsPassable(float GridX, float GridY,
        ERTSSpeedType SpeedType, const IRTSCatalogModule& Catalog) const noexcept = 0;
    [[nodiscard]] virtual bool CanPlaceBuilding(std::uint32_t OriginX, std::uint32_t OriginY,
        std::uint8_t Footprint, const IRTSCatalogModule& Catalog) const noexcept = 0;

    virtual void SetBuildingOccupancy(float CenterX, float CenterY, std::uint8_t Footprint,
        Maho::FEntity Building, bool bOccupied) noexcept = 0;
    virtual std::int32_t HarvestOreAt(float GridX, float GridY, std::int32_t RequestedAmount) noexcept = 0;
    virtual void CopyTerrainTiles(std::vector<ERTSTileTerrain>& OutTiles) const = 0;
};

class FRTSMapGridModule final : public IMapGridModule
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.MapGrid"; }

    bool OnInit(const Maho::FGameplayContext& Ctx) override
    {
        const auto* Catalog = Ctx.Require<IRTSCatalogModule>();
        Reset(KMapCols, KMapRows, Catalog);
        return true;
    }

    void OnShutdown(const Maho::FGameplayContext&) noexcept override
    {
        Cells.clear();
        Cols = 0u;
        Rows = 0u;
    }

    void Reset(std::uint32_t InCols, std::uint32_t InRows, const IRTSCatalogModule* Catalog) override
    {
        Cols = InCols;
        Rows = InRows;
        Cells.assign(static_cast<std::size_t>(Cols) * Rows, FMapCell{});

        std::int32_t DefaultOreAmount = 600;
        if (Catalog != nullptr)
        {
            if (const FTerrainDef* OreDef = Catalog->GetTerrain(ERTSTileTerrain::Ore))
            {
                if (OreDef->DefaultOre > 0) { DefaultOreAmount = OreDef->DefaultOre; }
            }
        }

        // Classic mirrored skirmish layout: central river + two bridge roads + gold ore patches.
        for (std::uint32_t Y = 0u; Y < Rows; ++Y)
        {
            for (std::uint32_t X = 0u; X < Cols; ++X)
            {
                FMapCell& Cell = Cells[IndexOf(X, Y)];
                const std::int32_t Diag = static_cast<std::int32_t>(X) + static_cast<std::int32_t>(Y);
                if (Diag >= 30 && Diag <= 32)
                {
                    if ((X >= 10u && X <= 13u) || (X >= 19u && X <= 22u))
                    {
                        Cell.Terrain = ERTSTileTerrain::Road;
                    }
                    else
                    {
                        Cell.Terrain = ERTSTileTerrain::Water;
                    }
                }
                const bool bPlayerOre = (X >= 11u && X <= 15u && Y >= 5u && Y <= 8u);
                const bool bEnemyOre  = (X >= 16u && X <= 20u && Y >= 23u && Y <= 26u);
                if (bPlayerOre || bEnemyOre)
                {
                    Cell.Terrain    = ERTSTileTerrain::Ore;
                    Cell.OreReserve = DefaultOreAmount;
                }
            }
        }
    }

    [[nodiscard]] std::uint32_t GetCols() const noexcept override { return Cols; }
    [[nodiscard]] std::uint32_t GetRows() const noexcept override { return Rows; }

    [[nodiscard]] bool InBounds(std::int32_t X, std::int32_t Y) const noexcept override
    {
        return X >= 0 && Y >= 0 && static_cast<std::uint32_t>(X) < Cols && static_cast<std::uint32_t>(Y) < Rows;
    }

    [[nodiscard]] const FMapCell* GetCell(std::uint32_t X, std::uint32_t Y) const noexcept override
    {
        return (X < Cols && Y < Rows) ? &Cells[IndexOf(X, Y)] : nullptr;
    }

    [[nodiscard]] FMapCell* GetCellMutable(std::uint32_t X, std::uint32_t Y) noexcept override
    {
        return (X < Cols && Y < Rows) ? &Cells[IndexOf(X, Y)] : nullptr;
    }

    [[nodiscard]] float GetPassSpeedMultiplier(float GridX, float GridY,
        ERTSSpeedType SpeedType, const IRTSCatalogModule& Catalog) const noexcept override
    {
        if (GridX < 0.5f || GridY < 0.5f
            || GridX >= static_cast<float>(Cols) - 0.5f
            || GridY >= static_cast<float>(Rows) - 0.5f)
        {
            return 0.0f;
        }
        const auto Cx = static_cast<std::uint32_t>(GridX);
        const auto Cy = static_cast<std::uint32_t>(GridY);
        const FMapCell* Cell = GetCell(Cx, Cy);
        if (Cell == nullptr) { return 0.0f; }
        if (SpeedType != ERTSSpeedType::Air && Cell->bBuildingBlocked != 0u)
        {
            return 0.0f;
        }
        return Catalog.GetTerrainSpeedMultiplier(Cell->Terrain, SpeedType);
    }

    [[nodiscard]] bool IsPassable(float GridX, float GridY,
        ERTSSpeedType SpeedType, const IRTSCatalogModule& Catalog) const noexcept override
    {
        return GetPassSpeedMultiplier(GridX, GridY, SpeedType, Catalog) > 0.0f;
    }

    [[nodiscard]] bool CanPlaceBuilding(std::uint32_t OriginX, std::uint32_t OriginY,
        std::uint8_t Footprint, const IRTSCatalogModule& Catalog) const noexcept override
    {
        if (Footprint == 0u || OriginX + Footprint > Cols || OriginY + Footprint > Rows)
        {
            return false;
        }
        for (std::uint32_t Dy = 0u; Dy < Footprint; ++Dy)
        {
            for (std::uint32_t Dx = 0u; Dx < Footprint; ++Dx)
            {
                const FMapCell* Cell = GetCell(OriginX + Dx, OriginY + Dy);
                if (Cell == nullptr || Cell->bBuildingBlocked != 0u) { return false; }
                const FTerrainDef* TDef = Catalog.GetTerrain(Cell->Terrain);
                if (TDef == nullptr || !TDef->bBuildable) { return false; }
            }
        }
        return true;
    }

    void SetBuildingOccupancy(float CenterX, float CenterY, std::uint8_t Footprint,
        Maho::FEntity Building, bool bOccupied) noexcept override
    {
        const std::int32_t StartX = static_cast<std::int32_t>(std::floor(CenterX - 0.5f * float(Footprint) + 0.5f));
        const std::int32_t StartY = static_cast<std::int32_t>(std::floor(CenterY - 0.5f * float(Footprint) + 0.5f));
        for (std::int32_t Dy = 0; Dy < static_cast<std::int32_t>(Footprint); ++Dy)
        {
            for (std::int32_t Dx = 0; Dx < static_cast<std::int32_t>(Footprint); ++Dx)
            {
                const std::int32_t X = StartX + Dx;
                const std::int32_t Y = StartY + Dy;
                if (!InBounds(X, Y)) { continue; }
                FMapCell& Cell = Cells[IndexOf(static_cast<std::uint32_t>(X), static_cast<std::uint32_t>(Y))];
                if (bOccupied)
                {
                    Cell.bBuildingBlocked = 1u;
                    Cell.BuildingEntity   = Building;
                }
                else if (Cell.BuildingEntity == Building || !Building.IsValid())
                {
                    Cell.bBuildingBlocked = 0u;
                    Cell.BuildingEntity   = Maho::KInvalidEntity;
                }
            }
        }
    }

    std::int32_t HarvestOreAt(float GridX, float GridY, std::int32_t RequestedAmount) noexcept override
    {
        if (RequestedAmount <= 0 || GridX < 0.0f || GridY < 0.0f) { return 0; }
        const auto Cx = static_cast<std::uint32_t>(GridX);
        const auto Cy = static_cast<std::uint32_t>(GridY);
        FMapCell* Cell = GetCellMutable(Cx, Cy);
        if (Cell == nullptr || Cell->OreReserve <= 0) { return 0; }
        const std::int32_t Taken = (std::min)(RequestedAmount, Cell->OreReserve);
        Cell->OreReserve -= Taken;
        if (Cell->OreReserve <= 0 && Cell->Terrain == ERTSTileTerrain::Ore)
        {
            Cell->Terrain = ERTSTileTerrain::Grass;
        }
        return Taken;
    }

    void CopyTerrainTiles(std::vector<ERTSTileTerrain>& OutTiles) const override
    {
        OutTiles.resize(Cells.size());
        for (std::size_t I = 0u; I < Cells.size(); ++I)
        {
            OutTiles[I] = Cells[I].Terrain;
        }
    }

private:
    [[nodiscard]] std::size_t IndexOf(std::uint32_t X, std::uint32_t Y) const noexcept
    {
        return static_cast<std::size_t>(Y) * Cols + X;
    }

    std::uint32_t         Cols = 0u;
    std::uint32_t         Rows = 0u;
    std::vector<FMapCell> Cells;
};

// ── 2. IFogShroudModule (Per-Faction Ref-Counted Sight & Shroud Layers) ──────────────────────────

class IFogShroudModule : public Maho::IGameplaySubmodule
{
public:
    virtual void Reset(std::uint32_t Cols, std::uint32_t Rows, std::uint8_t FactionCount) = 0;
    virtual void BeginVisibilityPass() noexcept = 0;
    virtual void StampVision(std::uint8_t FactionId, float GridX, float GridY, std::uint8_t SightRadius) noexcept = 0;
    [[nodiscard]] virtual std::uint8_t GetCellState(std::uint8_t FactionId, std::uint32_t X, std::uint32_t Y) const noexcept = 0;
    [[nodiscard]] virtual std::uint16_t GetVisionRefCount(std::uint8_t FactionId, std::uint32_t X, std::uint32_t Y) const noexcept = 0;
    virtual void CopyFactionFogMask(std::uint8_t FactionId, std::vector<std::uint8_t>& OutMask) const = 0;
};

class FRTSFogShroudModule final : public IFogShroudModule
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.FogShroud"; }

    bool OnInit(const Maho::FGameplayContext& Ctx) override
    {
        const auto* Map = Ctx.Require<IMapGridModule>();
        const std::uint32_t C = (Map != nullptr && Map->GetCols() > 0u) ? Map->GetCols() : KMapCols;
        const std::uint32_t R = (Map != nullptr && Map->GetRows() > 0u) ? Map->GetRows() : KMapRows;
        Reset(C, R, 2u);
        return true;
    }

    void OnShutdown(const Maho::FGameplayContext&) noexcept override
    {
        Layers.clear();
        Cols = 0u;
        Rows = 0u;
    }

    void Reset(std::uint32_t InCols, std::uint32_t InRows, std::uint8_t FactionCount) override
    {
        Cols = InCols;
        Rows = InRows;
        const std::size_t CellCount = static_cast<std::size_t>(Cols) * Rows;
        const std::size_t Count     = (std::min<std::size_t>)(KMaxFactions, (std::max<std::uint8_t>)(1u, FactionCount));
        Layers.clear();
        Layers.resize(Count);
        for (FFactionFogLayer& L : Layers)
        {
            L.Explored.assign(CellCount, 0u);
            L.RefCount.assign(CellCount, 0u);
        }
    }

    void BeginVisibilityPass() noexcept override
    {
        for (FFactionFogLayer& L : Layers)
        {
            std::fill(L.RefCount.begin(), L.RefCount.end(), std::uint16_t{ 0u });
        }
    }

    void StampVision(std::uint8_t FactionId, float GridX, float GridY, std::uint8_t SightRadius) noexcept override
    {
        if (FactionId >= Layers.size() || Cols == 0u || Rows == 0u) { return; }
        FFactionFogLayer& Layer = Layers[FactionId];
        const int R  = static_cast<int>(SightRadius);
        const int R2 = R * R;
        const int Cx = static_cast<int>(std::round(GridX));
        const int Cy = static_cast<int>(std::round(GridY));
        for (int Dy = -R; Dy <= R; ++Dy)
        {
            const int Y = Cy + Dy;
            if (Y < 0 || Y >= static_cast<int>(Rows)) { continue; }
            for (int Dx = -R; Dx <= R; ++Dx)
            {
                if (Dx * Dx + Dy * Dy > R2) { continue; }
                const int X = Cx + Dx;
                if (X < 0 || X >= static_cast<int>(Cols)) { continue; }
                const std::size_t Idx = static_cast<std::size_t>(Y) * Cols + static_cast<std::size_t>(X);
                Layer.Explored[Idx] = 1u;
                if (Layer.RefCount[Idx] < 0xFFFFu) { ++Layer.RefCount[Idx]; }
            }
        }
    }

    [[nodiscard]] std::uint8_t GetCellState(std::uint8_t FactionId, std::uint32_t X, std::uint32_t Y) const noexcept override
    {
        if (FactionId >= Layers.size() || X >= Cols || Y >= Rows) { return 0u; }
        const std::size_t Idx = static_cast<std::size_t>(Y) * Cols + X;
        const FFactionFogLayer& Layer = Layers[FactionId];
        if (Layer.RefCount[Idx] > 0u) { return 2u; }
        return Layer.Explored[Idx] ? 1u : 0u;
    }

    [[nodiscard]] std::uint16_t GetVisionRefCount(std::uint8_t FactionId, std::uint32_t X, std::uint32_t Y) const noexcept override
    {
        if (FactionId >= Layers.size() || X >= Cols || Y >= Rows) { return 0u; }
        return Layers[FactionId].RefCount[static_cast<std::size_t>(Y) * Cols + X];
    }

    void CopyFactionFogMask(std::uint8_t FactionId, std::vector<std::uint8_t>& OutMask) const override
    {
        const std::size_t CellCount = static_cast<std::size_t>(Cols) * Rows;
        OutMask.assign(CellCount, 0u);
        if (FactionId >= Layers.size()) { return; }
        const FFactionFogLayer& Layer = Layers[FactionId];
        for (std::size_t I = 0u; I < CellCount; ++I)
        {
            OutMask[I] = (Layer.RefCount[I] > 0u) ? 2u : (Layer.Explored[I] ? 1u : 0u);
        }
    }

private:
    struct FFactionFogLayer
    {
        std::vector<std::uint8_t>  Explored;
        std::vector<std::uint16_t> RefCount;
    };

    std::uint32_t                 Cols = 0u;
    std::uint32_t                 Rows = 0u;
    std::vector<FFactionFogLayer> Layers;
};

// ── 3. IFactionEconomyModule (Multi-Faction Credits, Power, Tech Prereqs, Population, Diplomacy) ─

struct FFactionRuntimeState
{
    std::uint8_t          FactionId          = 0u;
    std::int32_t          Credits            = 2500;
    std::int32_t          PowerProduced      = 0;
    std::int32_t          PowerConsumed      = 0;
    float                 PowerEfficiency    = 1.0f; ///< 1.0 normal, 0.5 low power
    bool                  bLowPower          = false;
    std::uint32_t         PopulationUsed     = 0u;
    std::uint32_t         PopulationCap      = 60u;
    std::uint8_t          AllyMask           = 0u;
    std::uint32_t         SpawnSerial        = 0u;
    FProductionQueueComp  BuildQueue{};
    std::vector<std::uint32_t> OwnedArchetypeCounts;
};

class IFactionEconomyModule : public Maho::IGameplaySubmodule
{
public:
    virtual void ResetFromCatalog(const IRTSCatalogModule& Catalog) = 0;
    [[nodiscard]] virtual std::size_t GetFactionCount() const noexcept = 0;
    [[nodiscard]] virtual const FFactionRuntimeState* GetFaction(std::uint8_t FactionId) const noexcept = 0;
    [[nodiscard]] virtual FFactionRuntimeState* GetFactionMutable(std::uint8_t FactionId) noexcept = 0;

    [[nodiscard]] virtual bool AreAllies(std::uint8_t FactionA, std::uint8_t FactionB) const noexcept = 0;
    [[nodiscard]] virtual bool AreHostile(std::uint8_t FactionA, std::uint8_t FactionB) const noexcept = 0;
    virtual void SetAllies(std::uint8_t FactionA, std::uint8_t FactionB, bool bAllied) noexcept = 0;

    virtual void BeginTechAndPowerRecompute() noexcept = 0;
    virtual void AccumulateEntity(std::uint8_t FactionId, const FArchetypeDef& Def,
        bool bPowerEnabled) noexcept = 0;
    virtual void FinalizePowerBalance() noexcept = 0;

    [[nodiscard]] virtual bool MeetsPrerequisites(std::uint8_t FactionId, const FArchetypeDef& Def) const noexcept = 0;
    virtual bool StartProduction(std::uint8_t FactionId, FArchetypeHandle Archetype,
        const IRTSCatalogModule& Catalog) noexcept = 0;
    virtual bool CancelProduction(std::uint8_t FactionId) noexcept = 0;
};

class FRTSFactionEconomyModule final : public IFactionEconomyModule
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.FactionEconomy"; }

    bool OnInit(const Maho::FGameplayContext& Ctx) override
    {
        const auto* Catalog = Ctx.Require<IRTSCatalogModule>();
        if (Catalog == nullptr || !Catalog->IsBaked()) { return false; }
        ResetFromCatalog(*Catalog);
        return true;
    }

    void OnShutdown(const Maho::FGameplayContext&) noexcept override
    {
        Factions.clear();
    }

    void ResetFromCatalog(const IRTSCatalogModule& Catalog) override
    {
        Factions.clear();
        const std::size_t NumArch = Catalog.GetArchetypes().size();
        for (const FFactionDef& FDef : Catalog.GetFactions())
        {
            if (FDef.Id >= Factions.size())
            {
                Factions.resize(static_cast<std::size_t>(FDef.Id) + 1u);
            }
            FFactionRuntimeState& St = Factions[FDef.Id];
            St                       = FFactionRuntimeState{};
            St.FactionId             = FDef.Id;
            St.Credits               = FDef.StartingCredits;
            St.PopulationCap         = FDef.BasePopulationCap;
            St.AllyMask              = static_cast<std::uint8_t>(FDef.AllyMask | (1u << FDef.Id));
            St.OwnedArchetypeCounts.assign(NumArch, 0u);
        }
    }

    [[nodiscard]] std::size_t GetFactionCount() const noexcept override { return Factions.size(); }

    [[nodiscard]] const FFactionRuntimeState* GetFaction(std::uint8_t FactionId) const noexcept override
    {
        return (FactionId < Factions.size()) ? &Factions[FactionId] : nullptr;
    }

    [[nodiscard]] FFactionRuntimeState* GetFactionMutable(std::uint8_t FactionId) noexcept override
    {
        return (FactionId < Factions.size()) ? &Factions[FactionId] : nullptr;
    }

    [[nodiscard]] bool AreAllies(std::uint8_t FactionA, std::uint8_t FactionB) const noexcept override
    {
        if (FactionA == FactionB) { return true; }
        const auto* Fa = GetFaction(FactionA);
        if (Fa == nullptr || FactionB >= KMaxFactions) { return false; }
        return (Fa->AllyMask & static_cast<std::uint8_t>(1u << FactionB)) != 0u;
    }

    [[nodiscard]] bool AreHostile(std::uint8_t FactionA, std::uint8_t FactionB) const noexcept override
    {
        return !AreAllies(FactionA, FactionB);
    }

    void SetAllies(std::uint8_t FactionA, std::uint8_t FactionB, bool bAllied) noexcept override
    {
        if (FactionA >= Factions.size() || FactionB >= Factions.size()
            || FactionA >= KMaxFactions || FactionB >= KMaxFactions)
        {
            return;
        }
        const std::uint8_t BitB = static_cast<std::uint8_t>(1u << FactionB);
        const std::uint8_t BitA = static_cast<std::uint8_t>(1u << FactionA);
        if (bAllied)
        {
            Factions[FactionA].AllyMask |= BitB;
            Factions[FactionB].AllyMask |= BitA;
        }
        else if (FactionA != FactionB)
        {
            Factions[FactionA].AllyMask &= static_cast<std::uint8_t>(~BitB);
            Factions[FactionB].AllyMask &= static_cast<std::uint8_t>(~BitA);
        }
    }

    void BeginTechAndPowerRecompute() noexcept override
    {
        for (FFactionRuntimeState& St : Factions)
        {
            St.PowerProduced  = 0;
            St.PowerConsumed  = 0;
            St.PopulationUsed = 0u;
            std::fill(St.OwnedArchetypeCounts.begin(), St.OwnedArchetypeCounts.end(), 0u);
        }
    }

    void AccumulateEntity(std::uint8_t FactionId, const FArchetypeDef& Def, bool bPowerEnabled) noexcept override
    {
        FFactionRuntimeState* St = GetFactionMutable(FactionId);
        if (St == nullptr) { return; }
        if (Def.Handle < St->OwnedArchetypeCounts.size())
        {
            ++St->OwnedArchetypeCounts[Def.Handle];
        }
        St->PopulationUsed += Def.PopulationCost;
        if (Def.bBuilding && bPowerEnabled)
        {
            if (Def.PowerDelta >= 0) { St->PowerProduced += Def.PowerDelta; }
            else                     { St->PowerConsumed += -Def.PowerDelta; }
        }
    }

    void FinalizePowerBalance() noexcept override
    {
        for (FFactionRuntimeState& St : Factions)
        {
            St.bLowPower       = (St.PowerProduced < St.PowerConsumed);
            St.PowerEfficiency = St.bLowPower ? 0.5f : 1.0f;
        }
    }

    [[nodiscard]] bool MeetsPrerequisites(std::uint8_t FactionId, const FArchetypeDef& Def) const noexcept override
    {
        const FFactionRuntimeState* St = GetFaction(FactionId);
        if (St == nullptr) { return false; }
        for (FArchetypeHandle Req : Def.Prerequisites)
        {
            if (Req >= St->OwnedArchetypeCounts.size() || St->OwnedArchetypeCounts[Req] == 0u)
            {
                return false;
            }
        }
        return true;
    }

    bool StartProduction(std::uint8_t FactionId, FArchetypeHandle Archetype,
        const IRTSCatalogModule& Catalog) noexcept override
    {
        FFactionRuntimeState* St = GetFactionMutable(FactionId);
        const FArchetypeDef* Def = Catalog.GetArchetype(Archetype);
        if (St == nullptr || Def == nullptr) { return false; }
        if (St->BuildQueue.ActiveArchetype != KInvalidHandle) { return false; }
        if (!MeetsPrerequisites(FactionId, *Def)) { return false; }
        if (!Def->bBuilding && (St->PopulationUsed + Def->PopulationCost) > St->PopulationCap)
        {
            return false;
        }
        if (Def->Cost <= 0 || St->Credits < (std::min)(50, Def->Cost)) { return false; }

        St->BuildQueue.ActiveArchetype = Archetype;
        St->BuildQueue.Category        = Def->BuildCategory;
        St->BuildQueue.bPaused         = 0u;
        St->BuildQueue.ElapsedSec      = 0.0f;
        St->BuildQueue.DurationSec     = Def->BuildTimeSec;
        St->BuildQueue.RemainingCost   = Def->Cost;
        St->BuildQueue.TotalCost       = Def->Cost;
        return true;
    }

    bool CancelProduction(std::uint8_t FactionId) noexcept override
    {
        FFactionRuntimeState* St = GetFactionMutable(FactionId);
        if (St == nullptr || St->BuildQueue.ActiveArchetype == KInvalidHandle) { return false; }
        const std::int32_t AlreadyPaid = St->BuildQueue.TotalCost - St->BuildQueue.RemainingCost;
        if (AlreadyPaid > 0)
        {
            St->Credits += AlreadyPaid;
        }
        St->BuildQueue = FProductionQueueComp{};
        return true;
    }

private:
    std::vector<FFactionRuntimeState> Factions;
};

// ── 4. ISimEventBusModule (One-Way SimEventRing + Deterministic Tick & Visual Traces) ────────────

enum class ERTSSimEventType : std::uint8_t
{
    UnitOrdered = 0,
    WeaponFired,
    EntityDamaged,
    EntityDestroyed,
    ProductionStarted,
    ProductionCompleted,
    LowPowerWarning,
    BaseUnderAttack,
    UnitPromoted,
    BuildingSold,
};

struct FRTSSimEvent
{
    std::uint64_t    Sequence     = 0u;
    std::uint64_t    SimTick      = 0u;
    ERTSSimEventType Type         = ERTSSimEventType::UnitOrdered;
    std::uint8_t     FactionId    = 0u;
    FArchetypeHandle Archetype    = KInvalidHandle;
    Maho::FEntity    SourceEntity{};
    Maho::FEntity    TargetEntity{};
    float            GridX        = 0.0f;
    float            GridY        = 0.0f;
    float            Value        = 0.0f;
};

class ISimEventBusModule : public Maho::IGameplaySubmodule
{
public:
    virtual void AdvanceTick() noexcept = 0;
    [[nodiscard]] virtual std::uint64_t GetSimTick() const noexcept = 0;

    virtual void PushEvent(ERTSSimEventType Type, std::uint8_t FactionId,
        float GridX = 0.0f, float GridY = 0.0f,
        Maho::FEntity Source = Maho::KInvalidEntity,
        Maho::FEntity Target = Maho::KInvalidEntity,
        FArchetypeHandle Archetype = KInvalidHandle,
        float Value = 0.0f) = 0;

    virtual std::size_t ReadEvents(std::uint64_t& InOutCursor, std::vector<FRTSSimEvent>& OutEvents) const = 0;
    [[nodiscard]] virtual std::uint64_t GetLatestSequence() const noexcept = 0;

    virtual void PushTrace(const FRTSProjectileTrace& Trace) = 0;
    virtual void DecayTraces(float Dt) noexcept = 0;
    [[nodiscard]] virtual const std::vector<FRTSProjectileTrace>& GetTraces() const noexcept = 0;
};

class FRTSSimEventBusModule final : public ISimEventBusModule
{
public:
    static constexpr std::size_t KRingCapacity = 1024u;

    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.SimEventBus"; }

    bool OnInit(const Maho::FGameplayContext&) override
    {
        SimTick  = 0u;
        NextSeq  = 1u;
        Count    = 0u;
        Traces.clear();
        return true;
    }

    void OnShutdown(const Maho::FGameplayContext&) noexcept override
    {
        Count = 0u;
        Traces.clear();
    }

    void AdvanceTick() noexcept override { ++SimTick; }
    [[nodiscard]] std::uint64_t GetSimTick() const noexcept override { return SimTick; }

    void PushEvent(ERTSSimEventType Type, std::uint8_t FactionId,
        float GridX, float GridY,
        Maho::FEntity Source, Maho::FEntity Target,
        FArchetypeHandle Archetype, float Value) override
    {
        FRTSSimEvent Ev{};
        Ev.Sequence     = NextSeq++;
        Ev.SimTick      = SimTick;
        Ev.Type         = Type;
        Ev.FactionId    = FactionId;
        Ev.Archetype    = Archetype;
        Ev.SourceEntity = Source;
        Ev.TargetEntity = Target;
        Ev.GridX        = GridX;
        Ev.GridY        = GridY;
        Ev.Value        = Value;

        Ring[(Ev.Sequence - 1u) % KRingCapacity] = Ev;
        if (Count < KRingCapacity) { ++Count; }
    }

    std::size_t ReadEvents(std::uint64_t& InOutCursor, std::vector<FRTSSimEvent>& OutEvents) const override
    {
        OutEvents.clear();
        const std::uint64_t Latest = GetLatestSequence();
        if (Latest == 0u || InOutCursor >= Latest) { return 0u; }

        const std::uint64_t Oldest = (Latest >= KRingCapacity) ? (Latest - KRingCapacity + 1u) : 1u;
        std::uint64_t Start        = (std::max)(InOutCursor + 1u, Oldest);
        for (std::uint64_t Seq = Start; Seq <= Latest; ++Seq)
        {
            OutEvents.push_back(Ring[(Seq - 1u) % KRingCapacity]);
        }
        InOutCursor = Latest;
        return OutEvents.size();
    }

    [[nodiscard]] std::uint64_t GetLatestSequence() const noexcept override
    {
        return (NextSeq > 1u) ? (NextSeq - 1u) : 0u;
    }

    void PushTrace(const FRTSProjectileTrace& Trace) override
    {
        Traces.push_back(Trace);
    }

    void DecayTraces(float Dt) noexcept override
    {
        for (FRTSProjectileTrace& Tr : Traces)
        {
            Tr.LifeRatio -= Dt * 3.5f;
        }
        Traces.erase(
            std::remove_if(Traces.begin(), Traces.end(),
                [](const FRTSProjectileTrace& Tr) { return Tr.LifeRatio <= 0.0f; }),
            Traces.end());
    }

    [[nodiscard]] const std::vector<FRTSProjectileTrace>& GetTraces() const noexcept override
    {
        return Traces;
    }

private:
    std::uint64_t                           SimTick = 0u;
    std::uint64_t                           NextSeq = 1u;
    std::size_t                             Count   = 0u;
    std::array<FRTSSimEvent, KRingCapacity> Ring{};
    std::vector<FRTSProjectileTrace>        Traces;
};

// ── 5. IAIDirectorModule (Reserved for M3 Skirmish AI — Lazily Registered, Zero Cost Until Used) ─

class IAIDirectorModule : public Maho::IGameplaySubmodule
{
public:
    virtual void EnableFactionAI(std::uint8_t FactionId, bool bEnabled) noexcept = 0;
    [[nodiscard]] virtual bool IsFactionAIEnabled(std::uint8_t FactionId) const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t GetDecisionCount() const noexcept = 0;
};

class FRTSAIDirectorModule final : public IAIDirectorModule
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.AIDirector"; }

    bool OnInit(const Maho::FGameplayContext& Ctx) override
    {
        EnabledMask = 0u;
        if (const auto* Catalog = Ctx.Require<IRTSCatalogModule>())
        {
            for (const FFactionDef& F : Catalog->GetFactions())
            {
                if (F.bIsAIDefault && F.Id < KMaxFactions)
                {
                    EnabledMask |= static_cast<std::uint8_t>(1u << F.Id);
                }
            }
        }
        return true;
    }

    void OnShutdown(const Maho::FGameplayContext&) noexcept override
    {
        EnabledMask   = 0u;
        DecisionCount = 0u;
    }

    void EnableFactionAI(std::uint8_t FactionId, bool bEnabled) noexcept override
    {
        if (FactionId >= KMaxFactions) { return; }
        const std::uint8_t Bit = static_cast<std::uint8_t>(1u << FactionId);
        if (bEnabled) { EnabledMask |= Bit; }
        else          { EnabledMask &= static_cast<std::uint8_t>(~Bit); }
    }

    [[nodiscard]] bool IsFactionAIEnabled(std::uint8_t FactionId) const noexcept override
    {
        return (FactionId < KMaxFactions) && ((EnabledMask & static_cast<std::uint8_t>(1u << FactionId)) != 0u);
    }

    [[nodiscard]] std::uint64_t GetDecisionCount() const noexcept override { return DecisionCount; }

private:
    std::uint8_t  EnabledMask   = 0u;
    std::uint64_t DecisionCount = 0u;
};

} // namespace ClassicRTS
