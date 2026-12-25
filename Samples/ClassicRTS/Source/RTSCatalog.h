// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief ClassicRTS Layer 5 -> Layer 3 Read-Only Catalog Module (`IRTSCatalogModule`) baked at load
///        time from Lua 5.4.7 static data scripts (`Data/factions.lua`, `terrain.lua`, `warheads.lua`,
///        `projectiles.lua`, `weapons.lua`, `buildings.lua`, `units.lua`) via `Plugins/Script`.
///
/// Architectural guarantees:
///   - Zero `static` global singletons: `IRTSCatalogModule` is a World-scoped `IGameplaySubmodule`
///     registered into `TGameplayFramework` via `RegisterLazySubmodule`.
///   - Lua scripts run inside a strict sandbox (`EScriptSandboxMode::Strict`) with explicit
///     instruction & `FMemory` limits, and the temporary `IScriptVM` is destroyed immediately after
///     baking so runtime simulation pays ZERO script overhead and ZERO string-hash lookups.
///   - All cross-references (`Weapon -> Projectile + Warhead`, `Archetype -> Primary/Secondary Weapon`,
///     `Archetype -> Prerequisites`) are validated and resolved into dense `uint16_t` handles.
#pragma once

#include "RTSTypes.h"

#include <GameplayFramework/GameplaySubmoduleHost.h>
#include <Paths/IPaths.h>
#include <Script/IScript.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ClassicRTS
{

// ── Baked Immutable Read-Only Catalog Records (Dense uint16_t Indexed) ───────────────────────────

struct FFactionDef
{
    std::uint8_t         Id                = 0u;
    std::string          Key;
    std::string          DisplayName;
    std::array<float, 4> Color{ 0.5f, 0.5f, 0.5f, 1.0f };
    std::int32_t         StartingCredits   = 2500;
    std::uint32_t        BasePopulationCap = 60u;
    bool                 bIsAIDefault      = false;
    std::uint8_t         AllyMask          = 0u;
};

struct FTerrainDef
{
    FTerrainHandle                       Handle      = KInvalidHandle;
    ERTSTileTerrain                      Type        = ERTSTileTerrain::Grass;
    std::string                          Key;
    bool                                 bBuildable  = true;
    bool                                 bHasOre     = false;
    std::int32_t                         DefaultOre  = 0;
    std::array<float, KSpeedTypeCount>   SpeedMults{ 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
};

struct FWarheadDef
{
    FWarheadHandle                      Handle          = KInvalidHandle;
    std::string                         Key;
    float                               SplashRadius    = 0.0f;
    float                               SplashMinFactor = 1.0f;
    bool                                bFriendlyFire   = false;
    std::array<float, KArmorTypeCount>  Verses{ 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
};

struct FProjectileDef
{
    FProjectileHandle  Handle     = KInvalidHandle;
    std::string        Key;
    ERTSProjectileKind Kind       = ERTSProjectileKind::Ballistic;
    float              Speed      = 18.0f;
    float              ArcHeight  = 0.0f;
    bool               bHoming    = false;
    float              TurnRate   = 0.0f;
    float              Inaccuracy = 0.0f;
};

struct FWeaponDef
{
    FWeaponHandle     Handle          = KInvalidHandle;
    std::string       Key;
    float             Damage          = 10.0f;
    float             Range           = 5.0f;
    float             MinRange        = 0.0f;
    float             RofSec          = 1.0f;
    std::uint8_t      Burst           = 1u;
    FProjectileHandle Projectile      = KInvalidHandle;
    FWarheadHandle    Warhead         = KInvalidHandle;
    bool              bCanTargetGround = true;
    bool              bCanTargetAir   = false;
};

struct FArchetypeDef
{
    FArchetypeHandle               Handle          = KInvalidHandle;
    std::string                    Key;
    std::string                    DisplayName;
    ERTSUnitKind                   Kind            = ERTSUnitKind::LightTank;
    bool                           bBuilding       = false;
    bool                           bIsRefinery     = false;
    bool                           bIsHarvester    = false;
    bool                           bHasTurret      = false;
    ERTSBuildCategory              BuildCategory   = ERTSBuildCategory::Vehicle;
    std::int32_t                   Cost            = 0;
    float                          BuildTimeSec    = 1.0f;
    float                          MaxHp           = 100.0f;
    ERTSArmorType                  Armor           = ERTSArmorType::None;
    float                          Speed           = 0.0f;
    ERTSSpeedType                  SpeedType       = ERTSSpeedType::Track;
    ERTSLocomotorType              Locomotor       = ERTSLocomotorType::None;
    float                          TurnRate        = 5.0f;
    float                          TurretTurnRate  = 5.0f;
    std::uint8_t                   SightRadius     = 6u;
    std::uint8_t                   Footprint       = 1u;
    std::int16_t                   PowerDelta      = 0;
    std::uint8_t                   PopulationCost  = 0u;
    float                          MaxCargo        = 0.0f;
    float                          GatherRate      = 0.0f;
    float                          XpValue         = 100.0f;
    FWeaponHandle                  PrimaryWeapon   = KInvalidHandle;
    FWeaponHandle                  SecondaryWeapon = KInvalidHandle;
    std::vector<FArchetypeHandle>  Prerequisites;
};

/// @brief Abstract World-scoped read-only Catalog submodule interface (Layer 5 -> Layer 3 boundary).
class IRTSCatalogModule : public Maho::IGameplaySubmodule
{
public:
    [[nodiscard]] virtual bool IsBaked() const noexcept = 0;
    [[nodiscard]] virtual std::string_view GetLastError() const noexcept = 0;
    [[nodiscard]] virtual std::string_view GetDataDirectory() const noexcept = 0;

    [[nodiscard]] virtual const std::vector<FFactionDef>&    GetFactions() const noexcept = 0;
    [[nodiscard]] virtual const std::vector<FTerrainDef>&    GetTerrains() const noexcept = 0;
    [[nodiscard]] virtual const std::vector<FWarheadDef>&    GetWarheads() const noexcept = 0;
    [[nodiscard]] virtual const std::vector<FProjectileDef>& GetProjectiles() const noexcept = 0;
    [[nodiscard]] virtual const std::vector<FWeaponDef>&     GetWeapons() const noexcept = 0;
    [[nodiscard]] virtual const std::vector<FArchetypeDef>&  GetArchetypes() const noexcept = 0;

    [[nodiscard]] virtual const FFactionDef*    GetFaction(std::uint8_t FactionId) const noexcept = 0;
    [[nodiscard]] virtual const FTerrainDef*    GetTerrain(ERTSTileTerrain Terrain) const noexcept = 0;
    [[nodiscard]] virtual const FWarheadDef*    GetWarhead(FWarheadHandle Handle) const noexcept = 0;
    [[nodiscard]] virtual const FProjectileDef* GetProjectile(FProjectileHandle Handle) const noexcept = 0;
    [[nodiscard]] virtual const FWeaponDef*     GetWeapon(FWeaponHandle Handle) const noexcept = 0;
    [[nodiscard]] virtual const FArchetypeDef*  GetArchetype(FArchetypeHandle Handle) const noexcept = 0;

    [[nodiscard]] virtual FArchetypeHandle  FindArchetypeByKey(std::string_view Key) const noexcept = 0;
    [[nodiscard]] virtual FArchetypeHandle  FindArchetypeByKind(ERTSUnitKind Kind) const noexcept = 0;
    [[nodiscard]] virtual FArchetypeHandle  FindArchetypeByBuildRequest(ERTSBuildRequest Req) const noexcept = 0;
    [[nodiscard]] virtual FWeaponHandle     FindWeaponByKey(std::string_view Key) const noexcept = 0;
    [[nodiscard]] virtual FProjectileHandle FindProjectileByKey(std::string_view Key) const noexcept = 0;
    [[nodiscard]] virtual FWarheadHandle    FindWarheadByKey(std::string_view Key) const noexcept = 0;

    /// @brief O(1) LandType x SpeedType speed multiplier lookup (0.0f = impassable).
    [[nodiscard]] virtual float GetTerrainSpeedMultiplier(
        ERTSTileTerrain Terrain, ERTSSpeedType SpeedType) const noexcept = 0;

    /// @brief O(1) Warhead x ArmorType Verses multiplier lookup.
    [[nodiscard]] virtual float GetWarheadVerses(
        FWarheadHandle Warhead, ERTSArmorType Armor) const noexcept = 0;
};

namespace CatalogDetail
{

[[nodiscard]] inline bool ParseArmorType(std::string_view Name, ERTSArmorType& Out) noexcept
{
    if (Name == "None")     { Out = ERTSArmorType::None;     return true; }
    if (Name == "Flak")     { Out = ERTSArmorType::Flak;     return true; }
    if (Name == "Plate")    { Out = ERTSArmorType::Plate;    return true; }
    if (Name == "Light")    { Out = ERTSArmorType::Light;    return true; }
    if (Name == "Medium")   { Out = ERTSArmorType::Medium;   return true; }
    if (Name == "Heavy")    { Out = ERTSArmorType::Heavy;    return true; }
    if (Name == "Wood")     { Out = ERTSArmorType::Wood;     return true; }
    if (Name == "Steel")    { Out = ERTSArmorType::Steel;    return true; }
    if (Name == "Concrete") { Out = ERTSArmorType::Concrete; return true; }
    return false;
}

[[nodiscard]] inline bool ParseSpeedType(std::string_view Name, ERTSSpeedType& Out) noexcept
{
    if (Name == "Foot")  { Out = ERTSSpeedType::Foot;  return true; }
    if (Name == "Wheel") { Out = ERTSSpeedType::Wheel; return true; }
    if (Name == "Track") { Out = ERTSSpeedType::Track; return true; }
    if (Name == "Hover") { Out = ERTSSpeedType::Hover; return true; }
    if (Name == "Air")   { Out = ERTSSpeedType::Air;   return true; }
    return false;
}

[[nodiscard]] inline bool ParseLocomotorType(std::string_view Name, ERTSLocomotorType& Out) noexcept
{
    if (Name == "None" || Name.empty()) { Out = ERTSLocomotorType::None;    return true; }
    if (Name == "Foot")                 { Out = ERTSLocomotorType::Foot;    return true; }
    if (Name == "Drive")                { Out = ERTSLocomotorType::Drive;   return true; }
    if (Name == "Hover")                { Out = ERTSLocomotorType::Hover;   return true; }
    if (Name == "Fly")                  { Out = ERTSLocomotorType::Fly;     return true; }
    if (Name == "Jumpjet")              { Out = ERTSLocomotorType::Jumpjet; return true; }
    return false;
}

[[nodiscard]] inline bool ParseProjectileKind(std::string_view Name, ERTSProjectileKind& Out) noexcept
{
    if (Name == "Hitscan")   { Out = ERTSProjectileKind::Hitscan;   return true; }
    if (Name == "Ballistic") { Out = ERTSProjectileKind::Ballistic; return true; }
    if (Name == "Missile")   { Out = ERTSProjectileKind::Missile;   return true; }
    if (Name == "Beam")      { Out = ERTSProjectileKind::Beam;      return true; }
    return false;
}

[[nodiscard]] inline bool ParseBuildCategory(std::string_view Name, ERTSBuildCategory& Out) noexcept
{
    if (Name == "Building") { Out = ERTSBuildCategory::Building; return true; }
    if (Name == "Defense")  { Out = ERTSBuildCategory::Defense;  return true; }
    if (Name == "Infantry") { Out = ERTSBuildCategory::Infantry; return true; }
    if (Name == "Vehicle")  { Out = ERTSBuildCategory::Vehicle;  return true; }
    return false;
}

[[nodiscard]] inline std::string GetStrField(const Maho::FScriptValue& Map, std::string_view Key,
    std::string_view Default = {})
{
    if (const auto* V = Map.FindMapValue(Key))
    {
        if (V->IsString()) { return std::string(V->AsString()); }
    }
    return std::string(Default);
}

[[nodiscard]] inline double GetNumField(const Maho::FScriptValue& Map, std::string_view Key, double Default = 0.0)
{
    if (const auto* V = Map.FindMapValue(Key))
    {
        if (V->IsNumber()) { return V->AsDouble(Default); }
    }
    return Default;
}

[[nodiscard]] inline std::int64_t GetIntField(const Maho::FScriptValue& Map, std::string_view Key, std::int64_t Default = 0)
{
    if (const auto* V = Map.FindMapValue(Key))
    {
        if (V->IsNumber()) { return V->AsInt(Default); }
    }
    return Default;
}

[[nodiscard]] inline bool GetBoolField(const Maho::FScriptValue& Map, std::string_view Key, bool Default = false)
{
    if (const auto* V = Map.FindMapValue(Key))
    {
        if (V->IsBool()) { return V->AsBool(Default); }
    }
    return Default;
}

[[nodiscard]] inline bool ReadUtf8File(const std::filesystem::path& FilePath, std::string& OutText)
{
    std::ifstream In(FilePath, std::ios::binary);
    if (!In.is_open()) { return false; }
    std::ostringstream Ss;
    Ss << In.rdbuf();
    OutText = Ss.str();
    return true;
}

} // namespace CatalogDetail

/// @brief Default Lua 5.4.7 backed Catalog baker submodule.
///        Can load scripts from a physical directory, a mounted `IVirtualFileSystem` prefix, or an
///        explicit in-memory map (ideal for hermetic unit/CI tests).
class FRTSLuaCatalogModule final : public IRTSCatalogModule
{
public:
    explicit FRTSLuaCatalogModule(std::string InDataDirOverride = {},
        std::unordered_map<std::string, std::string> InMemoryScripts = {})
        : DataDirOverride(std::move(InDataDirOverride))
        , MemoryScripts(std::move(InMemoryScripts))
    {
    }

    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.Catalog"; }

    bool OnInit(const Maho::FGameplayContext&) override
    {
        return BakeFromScripts();
    }

    void OnShutdown(const Maho::FGameplayContext&) noexcept override
    {
        ClearBakedData();
    }

    [[nodiscard]] bool IsBaked() const noexcept override { return bBaked; }
    [[nodiscard]] std::string_view GetLastError() const noexcept override { return LastError; }
    [[nodiscard]] std::string_view GetDataDirectory() const noexcept override { return ResolvedDataDir; }

    [[nodiscard]] const std::vector<FFactionDef>&    GetFactions() const noexcept override { return Factions; }
    [[nodiscard]] const std::vector<FTerrainDef>&    GetTerrains() const noexcept override { return Terrains; }
    [[nodiscard]] const std::vector<FWarheadDef>&    GetWarheads() const noexcept override { return Warheads; }
    [[nodiscard]] const std::vector<FProjectileDef>& GetProjectiles() const noexcept override { return Projectiles; }
    [[nodiscard]] const std::vector<FWeaponDef>&     GetWeapons() const noexcept override { return Weapons; }
    [[nodiscard]] const std::vector<FArchetypeDef>&  GetArchetypes() const noexcept override { return Archetypes; }

    [[nodiscard]] const FFactionDef* GetFaction(std::uint8_t FactionId) const noexcept override
    {
        for (const FFactionDef& F : Factions)
        {
            if (F.Id == FactionId) { return &F; }
        }
        return nullptr;
    }

    [[nodiscard]] const FTerrainDef* GetTerrain(ERTSTileTerrain Terrain) const noexcept override
    {
        const std::size_t Idx = static_cast<std::size_t>(Terrain);
        return (Idx < TerrainByEnum.size() && TerrainByEnum[Idx] < Terrains.size())
            ? &Terrains[TerrainByEnum[Idx]]
            : nullptr;
    }

    [[nodiscard]] const FWarheadDef* GetWarhead(FWarheadHandle Handle) const noexcept override
    {
        return (Handle < Warheads.size()) ? &Warheads[Handle] : nullptr;
    }

    [[nodiscard]] const FProjectileDef* GetProjectile(FProjectileHandle Handle) const noexcept override
    {
        return (Handle < Projectiles.size()) ? &Projectiles[Handle] : nullptr;
    }

    [[nodiscard]] const FWeaponDef* GetWeapon(FWeaponHandle Handle) const noexcept override
    {
        return (Handle < Weapons.size()) ? &Weapons[Handle] : nullptr;
    }

    [[nodiscard]] const FArchetypeDef* GetArchetype(FArchetypeHandle Handle) const noexcept override
    {
        return (Handle < Archetypes.size()) ? &Archetypes[Handle] : nullptr;
    }

    [[nodiscard]] FArchetypeHandle FindArchetypeByKey(std::string_view Key) const noexcept override
    {
        const auto It = ArchetypeKeyToHandle.find(std::string(Key));
        return (It != ArchetypeKeyToHandle.end()) ? It->second : KInvalidHandle;
    }

    [[nodiscard]] FArchetypeHandle FindArchetypeByKind(ERTSUnitKind Kind) const noexcept override
    {
        const std::size_t Idx = static_cast<std::size_t>(Kind);
        return (Idx < KindToArchetype.size()) ? KindToArchetype[Idx] : KInvalidHandle;
    }

    [[nodiscard]] FArchetypeHandle FindArchetypeByBuildRequest(ERTSBuildRequest Req) const noexcept override
    {
        switch (Req)
        {
        case ERTSBuildRequest::PowerPlant:  return FindArchetypeByKind(ERTSUnitKind::PowerPlant);
        case ERTSBuildRequest::Infantry:    return FindArchetypeByKind(ERTSUnitKind::Infantry);
        case ERTSBuildRequest::LightTank:   return FindArchetypeByKind(ERTSUnitKind::LightTank);
        case ERTSBuildRequest::Harvester:   return FindArchetypeByKind(ERTSUnitKind::Harvester);
        case ERTSBuildRequest::PrismTower:  return FindArchetypeByKind(ERTSUnitKind::PrismTower);
        case ERTSBuildRequest::RocketBuggy: return FindArchetypeByKind(ERTSUnitKind::RocketBuggy);
        case ERTSBuildRequest::None:
        default:                            return KInvalidHandle;
        }
    }

    [[nodiscard]] FWeaponHandle FindWeaponByKey(std::string_view Key) const noexcept override
    {
        const auto It = WeaponKeyToHandle.find(std::string(Key));
        return (It != WeaponKeyToHandle.end()) ? It->second : KInvalidHandle;
    }

    [[nodiscard]] FProjectileHandle FindProjectileByKey(std::string_view Key) const noexcept override
    {
        const auto It = ProjectileKeyToHandle.find(std::string(Key));
        return (It != ProjectileKeyToHandle.end()) ? It->second : KInvalidHandle;
    }

    [[nodiscard]] FWarheadHandle FindWarheadByKey(std::string_view Key) const noexcept override
    {
        const auto It = WarheadKeyToHandle.find(std::string(Key));
        return (It != WarheadKeyToHandle.end()) ? It->second : KInvalidHandle;
    }

    [[nodiscard]] float GetTerrainSpeedMultiplier(
        ERTSTileTerrain Terrain, ERTSSpeedType SpeedType) const noexcept override
    {
        const FTerrainDef* Def = GetTerrain(Terrain);
        const std::size_t S = static_cast<std::size_t>(SpeedType);
        if (Def == nullptr || S >= KSpeedTypeCount) { return 0.0f; }
        return Def->SpeedMults[S];
    }

    [[nodiscard]] float GetWarheadVerses(
        FWarheadHandle Warhead, ERTSArmorType Armor) const noexcept override
    {
        const FWarheadDef* Def = GetWarhead(Warhead);
        const std::size_t A = static_cast<std::size_t>(Armor);
        if (Def == nullptr || A >= KArmorTypeCount) { return 1.0f; }
        return Def->Verses[A];
    }

private:
    void ClearBakedData() noexcept
    {
        bBaked = false;
        Factions.clear();
        Terrains.clear();
        Warheads.clear();
        Projectiles.clear();
        Weapons.clear();
        Archetypes.clear();
        ArchetypeKeyToHandle.clear();
        WeaponKeyToHandle.clear();
        ProjectileKeyToHandle.clear();
        WarheadKeyToHandle.clear();
        TerrainByEnum.fill(KInvalidHandle);
        KindToArchetype.fill(KInvalidHandle);
    }

    bool Fail(std::string Msg)
    {
        ClearBakedData();
        LastError = std::move(Msg);
        return false;
    }

    bool ResolveScriptText(std::string_view FileName, std::string& OutSource, std::string& OutChunkName)
    {
        // 1. Explicit in-memory script map (hermetic test override).
        if (!MemoryScripts.empty())
        {
            const auto It = MemoryScripts.find(std::string(FileName));
            if (It != MemoryScripts.end())
            {
                OutSource    = It->second;
                OutChunkName = std::string("memory://") + std::string(FileName);
                return true;
            }
            return false;
        }

        // 2. Mounted VFS (`/ClassicRTS/Data/<file>` or `/Data/<file>`).
        if (auto Vfs = Maho::GetVFS())
        {
            const std::string VPath1 = std::string("/ClassicRTS/Data/") + std::string(FileName);
            if (Vfs->Exists(VPath1) && Vfs->ReadTextFile(VPath1, OutSource))
            {
                OutChunkName = VPath1;
                return true;
            }
            const std::string VPath2 = std::string("/Data/") + std::string(FileName);
            if (Vfs->Exists(VPath2) && Vfs->ReadTextFile(VPath2, OutSource))
            {
                OutChunkName = VPath2;
                return true;
            }
        }

        // 3. Physical directory lookup (explicit override -> beside executable -> compile-time fallback).
        if (ResolvedDataDir.empty())
        {
            std::vector<std::filesystem::path> Candidates;
            if (!DataDirOverride.empty())
            {
                Candidates.emplace_back(DataDirOverride);
            }
            if (auto Paths = Maho::GetPaths())
            {
                const std::filesystem::path ExeDir = Paths->GetExecutableDir();
                Candidates.push_back(ExeDir / "ClassicRTSData");
                Candidates.push_back(ExeDir / "Data");
                Candidates.push_back(ExeDir / "Assets" / "Data");
            }
            Candidates.push_back(std::filesystem::current_path() / "ClassicRTSData");
            Candidates.push_back(std::filesystem::current_path() / "Data");
            Candidates.push_back(std::filesystem::current_path() / "Samples" / "ClassicRTS" / "Data");
#ifdef CLASSICRTS_SOURCE_DATA_DIR
            Candidates.emplace_back(CLASSICRTS_SOURCE_DATA_DIR);
#endif
            for (const std::filesystem::path& Dir : Candidates)
            {
                std::error_code Ec;
                if (std::filesystem::exists(Dir / "factions.lua", Ec) && !Ec)
                {
                    ResolvedDataDir = Dir.string();
                    break;
                }
            }
        }

        if (ResolvedDataDir.empty())
        {
            return false;
        }
        const std::filesystem::path FullPath = std::filesystem::path(ResolvedDataDir) / std::string(FileName);
        if (!CatalogDetail::ReadUtf8File(FullPath, OutSource))
        {
            return false;
        }
        OutChunkName = FullPath.string();
        return true;
    }

    bool EvalTableScript(Maho::IScriptVM& Vm, std::string_view FileName, Maho::FScriptValue& OutRoot)
    {
        std::string Source;
        std::string ChunkName;
        if (!ResolveScriptText(FileName, Source, ChunkName))
        {
            return Fail("Failed to locate catalog script: " + std::string(FileName));
        }
        auto Res = Vm.ExecuteSource(Source, ChunkName);
        if (!Res)
        {
            return Fail("Lua error in " + ChunkName + ": " + Res.Error.Message);
        }
        if (!Res.Value.IsMap())
        {
            return Fail("Catalog script did not return a table: " + ChunkName);
        }
        OutRoot = std::move(Res.Value);
        return true;
    }

    bool BakeFromScripts()
    {
        ClearBakedData();
        LastError.clear();

        auto ScriptRuntime = Maho::GetScriptRuntime();
        if (!ScriptRuntime)
        {
            return Fail("Script runtime service (`IScriptRuntime`) is not installed");
        }

        Maho::FScriptVMDesc VmDesc{};
        VmDesc.Name                   = "ClassicRTS.CatalogBaker";
        VmDesc.SandboxMode            = Maho::EScriptSandboxMode::Strict;
        VmDesc.MaxMemoryBytes         = 4u * 1024u * 1024u; // 4 MiB hard cap via FMemory
        VmDesc.MaxInstructionsPerCall = 500000u;

        auto VmRes = ScriptRuntime->CreateVM(VmDesc);
        if (!VmRes || !VmRes.Value)
        {
            return Fail("Failed to create Lua catalog baker VM: " + VmRes.Error.Message);
        }
        std::unique_ptr<Maho::IScriptVM> Vm = std::move(VmRes.Value);

        Maho::FScriptValue FactionsDoc, TerrainDoc, WarheadsDoc, ProjectilesDoc, WeaponsDoc, BuildingsDoc, UnitsDoc;
        if (!EvalTableScript(*Vm, "factions.lua",    FactionsDoc))    { return false; }
        if (!EvalTableScript(*Vm, "terrain.lua",     TerrainDoc))     { return false; }
        if (!EvalTableScript(*Vm, "warheads.lua",    WarheadsDoc))    { return false; }
        if (!EvalTableScript(*Vm, "projectiles.lua", ProjectilesDoc)) { return false; }
        if (!EvalTableScript(*Vm, "weapons.lua",     WeaponsDoc))     { return false; }
        if (!EvalTableScript(*Vm, "buildings.lua",   BuildingsDoc))   { return false; }
        if (!EvalTableScript(*Vm, "units.lua",       UnitsDoc))       { return false; }

        // Destroy the temporary baking VM before finishing — runtime simulation never touches Lua.
        Vm.reset();

        if (!BakeFactions(FactionsDoc))       { return false; }
        if (!BakeTerrains(TerrainDoc))        { return false; }
        if (!BakeWarheads(WarheadsDoc))       { return false; }
        if (!BakeProjectiles(ProjectilesDoc)) { return false; }
        if (!BakeWeapons(WeaponsDoc))         { return false; }

        std::vector<std::pair<FArchetypeHandle, std::vector<std::string>>> PendingPrereqs;
        if (!BakeArchetypesList(BuildingsDoc, "buildings", true,  PendingPrereqs)) { return false; }
        if (!BakeArchetypesList(UnitsDoc,     "units",     false, PendingPrereqs)) { return false; }

        // Resolve prerequisite keys to dense FArchetypeHandle references.
        for (const auto& [Handle, PrereqKeys] : PendingPrereqs)
        {
            FArchetypeDef& Def = Archetypes[Handle];
            for (const std::string& PKey : PrereqKeys)
            {
                const FArchetypeHandle PHandle = FindArchetypeByKey(PKey);
                if (PHandle == KInvalidHandle)
                {
                    return Fail("Archetype '" + Def.Key + "' references unknown prerequisite '" + PKey + "'");
                }
                Def.Prerequisites.push_back(PHandle);
            }
        }

        bBaked = true;
        return true;
    }

    bool BakeFactions(const Maho::FScriptValue& Doc)
    {
        const auto* ListVal = Doc.FindMapValue("factions");
        const auto* Arr = (ListVal != nullptr) ? ListVal->TryGetArray() : nullptr;
        if (Arr == nullptr || Arr->empty())
        {
            return Fail("factions.lua must define a non-empty 'factions' array");
        }
        for (const Maho::FScriptValue& Item : *Arr)
        {
            if (!Item.IsMap()) { return Fail("factions.lua entry is not a table"); }
            const std::int64_t IdVal = CatalogDetail::GetIntField(Item, "id", -1);
            if (IdVal < 0 || IdVal >= static_cast<std::int64_t>(KMaxFactions))
            {
                return Fail("factions.lua contains out-of-range faction id");
            }
            FFactionDef F{};
            F.Id                = static_cast<std::uint8_t>(IdVal);
            F.Key               = CatalogDetail::GetStrField(Item, "key");
            F.DisplayName       = CatalogDetail::GetStrField(Item, "display_name", F.Key);
            F.StartingCredits   = static_cast<std::int32_t>(CatalogDetail::GetIntField(Item, "starting_credits", 2500));
            F.BasePopulationCap = static_cast<std::uint32_t>(CatalogDetail::GetIntField(Item, "base_population_cap", 60));
            F.bIsAIDefault      = CatalogDetail::GetBoolField(Item, "is_ai_default", false);
            F.AllyMask          = static_cast<std::uint8_t>(1u << F.Id);

            if (const auto* ColVal = Item.FindMapValue("color"))
            {
                if (const auto* ColArr = ColVal->TryGetArray(); ColArr && ColArr->size() >= 4u)
                {
                    for (std::size_t C = 0; C < 4u; ++C)
                    {
                        F.Color[C] = static_cast<float>((*ColArr)[C].AsDouble(1.0));
                    }
                }
            }
            if (const auto* AlliesVal = Item.FindMapValue("allies"))
            {
                if (const auto* AlliesArr = AlliesVal->TryGetArray())
                {
                    for (const Maho::FScriptValue& AllyIdVal : *AlliesArr)
                    {
                        const std::int64_t AllyId = AllyIdVal.AsInt(-1);
                        if (AllyId >= 0 && AllyId < static_cast<std::int64_t>(KMaxFactions))
                        {
                            F.AllyMask |= static_cast<std::uint8_t>(1u << AllyId);
                        }
                    }
                }
            }
            if (F.Key.empty()) { return Fail("factions.lua entry missing 'key'"); }
            Factions.push_back(std::move(F));
        }
        return true;
    }

    bool BakeTerrains(const Maho::FScriptValue& Doc)
    {
        const auto* ListVal = Doc.FindMapValue("terrains");
        const auto* Arr = (ListVal != nullptr) ? ListVal->TryGetArray() : nullptr;
        if (Arr == nullptr || Arr->empty())
        {
            return Fail("terrain.lua must define a non-empty 'terrains' array");
        }
        for (const Maho::FScriptValue& Item : *Arr)
        {
            if (!Item.IsMap()) { return Fail("terrain.lua entry is not a table"); }
            const std::int64_t IdVal = CatalogDetail::GetIntField(Item, "id", -1);
            if (IdVal < 0 || IdVal >= static_cast<std::int64_t>(ERTSTileTerrain::Count))
            {
                return Fail("terrain.lua entry has invalid terrain id");
            }
            FTerrainDef T{};
            T.Handle     = static_cast<FTerrainHandle>(Terrains.size());
            T.Type       = static_cast<ERTSTileTerrain>(IdVal);
            T.Key        = CatalogDetail::GetStrField(Item, "key");
            T.bBuildable = CatalogDetail::GetBoolField(Item, "buildable", true);
            T.bHasOre    = CatalogDetail::GetBoolField(Item, "has_ore", false);
            T.DefaultOre = static_cast<std::int32_t>(CatalogDetail::GetIntField(Item, "default_ore", 0));

            if (const auto* SpeedVal = Item.FindMapValue("speed"))
            {
                if (const auto* SpeedMap = SpeedVal->TryGetMap())
                {
                    for (const Maho::FScriptMapEntry& Entry : *SpeedMap)
                    {
                        ERTSSpeedType St{};
                        if (!CatalogDetail::ParseSpeedType(Entry.Key, St))
                        {
                            return Fail("terrain.lua unknown SpeedType '" + Entry.Key + "'");
                        }
                        T.SpeedMults[static_cast<std::size_t>(St)] =
                            (std::max)(0.0f, static_cast<float>(Entry.Value.AsDouble(0.0)));
                    }
                }
            }
            TerrainByEnum[static_cast<std::size_t>(T.Type)] = T.Handle;
            Terrains.push_back(std::move(T));
        }
        return true;
    }

    bool BakeWarheads(const Maho::FScriptValue& Doc)
    {
        const auto* ListVal = Doc.FindMapValue("warheads");
        const auto* Arr = (ListVal != nullptr) ? ListVal->TryGetArray() : nullptr;
        if (Arr == nullptr || Arr->empty())
        {
            return Fail("warheads.lua must define a non-empty 'warheads' array");
        }
        for (const Maho::FScriptValue& Item : *Arr)
        {
            if (!Item.IsMap()) { return Fail("warheads.lua entry is not a table"); }
            FWarheadDef W{};
            W.Handle          = static_cast<FWarheadHandle>(Warheads.size());
            W.Key             = CatalogDetail::GetStrField(Item, "key");
            W.SplashRadius    = (std::max)(0.0f, static_cast<float>(CatalogDetail::GetNumField(Item, "splash_radius", 0.0)));
            W.SplashMinFactor = std::clamp(static_cast<float>(CatalogDetail::GetNumField(Item, "splash_min_factor", 1.0)), 0.0f, 1.0f);
            W.bFriendlyFire   = CatalogDetail::GetBoolField(Item, "friendly_fire", false);
            if (W.Key.empty()) { return Fail("warheads.lua entry missing 'key'"); }
            if (WarheadKeyToHandle.contains(W.Key)) { return Fail("Duplicate warhead key: " + W.Key); }

            if (const auto* VersesVal = Item.FindMapValue("verses"))
            {
                if (const auto* VersesMap = VersesVal->TryGetMap())
                {
                    for (const Maho::FScriptMapEntry& Entry : *VersesMap)
                    {
                        ERTSArmorType Armor{};
                        if (!CatalogDetail::ParseArmorType(Entry.Key, Armor))
                        {
                            return Fail("warheads.lua unknown ArmorType '" + Entry.Key + "'");
                        }
                        W.Verses[static_cast<std::size_t>(Armor)] =
                            (std::max)(0.0f, static_cast<float>(Entry.Value.AsDouble(1.0)));
                    }
                }
            }
            WarheadKeyToHandle.emplace(W.Key, W.Handle);
            Warheads.push_back(std::move(W));
        }
        return true;
    }

    bool BakeProjectiles(const Maho::FScriptValue& Doc)
    {
        const auto* ListVal = Doc.FindMapValue("projectiles");
        const auto* Arr = (ListVal != nullptr) ? ListVal->TryGetArray() : nullptr;
        if (Arr == nullptr || Arr->empty())
        {
            return Fail("projectiles.lua must define a non-empty 'projectiles' array");
        }
        for (const Maho::FScriptValue& Item : *Arr)
        {
            if (!Item.IsMap()) { return Fail("projectiles.lua entry is not a table"); }
            FProjectileDef P{};
            P.Handle     = static_cast<FProjectileHandle>(Projectiles.size());
            P.Key        = CatalogDetail::GetStrField(Item, "key");
            const std::string KindStr = CatalogDetail::GetStrField(Item, "kind", "Ballistic");
            if (!CatalogDetail::ParseProjectileKind(KindStr, P.Kind))
            {
                return Fail("projectiles.lua unknown projectile kind '" + KindStr + "'");
            }
            P.Speed      = (std::max)(0.1f, static_cast<float>(CatalogDetail::GetNumField(Item, "speed", 18.0)));
            P.ArcHeight  = (std::max)(0.0f, static_cast<float>(CatalogDetail::GetNumField(Item, "arc_height", 0.0)));
            P.bHoming    = CatalogDetail::GetBoolField(Item, "homing", false);
            P.TurnRate   = (std::max)(0.0f, static_cast<float>(CatalogDetail::GetNumField(Item, "turn_rate", 0.0)));
            P.Inaccuracy = (std::max)(0.0f, static_cast<float>(CatalogDetail::GetNumField(Item, "inaccuracy", 0.0)));
            if (P.Key.empty()) { return Fail("projectiles.lua entry missing 'key'"); }
            if (ProjectileKeyToHandle.contains(P.Key)) { return Fail("Duplicate projectile key: " + P.Key); }

            ProjectileKeyToHandle.emplace(P.Key, P.Handle);
            Projectiles.push_back(std::move(P));
        }
        return true;
    }

    bool BakeWeapons(const Maho::FScriptValue& Doc)
    {
        const auto* ListVal = Doc.FindMapValue("weapons");
        const auto* Arr = (ListVal != nullptr) ? ListVal->TryGetArray() : nullptr;
        if (Arr == nullptr || Arr->empty())
        {
            return Fail("weapons.lua must define a non-empty 'weapons' array");
        }
        for (const Maho::FScriptValue& Item : *Arr)
        {
            if (!Item.IsMap()) { return Fail("weapons.lua entry is not a table"); }
            FWeaponDef W{};
            W.Handle           = static_cast<FWeaponHandle>(Weapons.size());
            W.Key              = CatalogDetail::GetStrField(Item, "key");
            W.Damage           = (std::max)(0.0f, static_cast<float>(CatalogDetail::GetNumField(Item, "damage", 10.0)));
            W.Range            = (std::max)(0.5f, static_cast<float>(CatalogDetail::GetNumField(Item, "range", 5.0)));
            W.MinRange         = (std::max)(0.0f, static_cast<float>(CatalogDetail::GetNumField(Item, "min_range", 0.0)));
            W.RofSec           = (std::max)(0.05f, static_cast<float>(CatalogDetail::GetNumField(Item, "rof_sec", 1.0)));
            W.Burst            = static_cast<std::uint8_t>((std::max<std::int64_t>)(1, CatalogDetail::GetIntField(Item, "burst", 1)));
            W.bCanTargetGround = CatalogDetail::GetBoolField(Item, "can_target_ground", true);
            W.bCanTargetAir    = CatalogDetail::GetBoolField(Item, "can_target_air", false);

            const std::string ProjKey = CatalogDetail::GetStrField(Item, "projectile");
            const std::string WhKey   = CatalogDetail::GetStrField(Item, "warhead");
            W.Projectile              = FindProjectileByKey(ProjKey);
            W.Warhead                 = FindWarheadByKey(WhKey);
            if (W.Key.empty()) { return Fail("weapons.lua entry missing 'key'"); }
            if (WeaponKeyToHandle.contains(W.Key)) { return Fail("Duplicate weapon key: " + W.Key); }
            if (W.Projectile == KInvalidHandle)
            {
                return Fail("Weapon '" + W.Key + "' references unknown projectile '" + ProjKey + "'");
            }
            if (W.Warhead == KInvalidHandle)
            {
                return Fail("Weapon '" + W.Key + "' references unknown warhead '" + WhKey + "'");
            }

            WeaponKeyToHandle.emplace(W.Key, W.Handle);
            Weapons.push_back(std::move(W));
        }
        return true;
    }

    bool BakeArchetypesList(const Maho::FScriptValue& Doc, std::string_view FieldName, bool bBuilding,
        std::vector<std::pair<FArchetypeHandle, std::vector<std::string>>>& OutPrereqs)
    {
        const auto* ListVal = Doc.FindMapValue(FieldName);
        const auto* Arr = (ListVal != nullptr) ? ListVal->TryGetArray() : nullptr;
        if (Arr == nullptr || Arr->empty())
        {
            return Fail("Catalog missing non-empty '" + std::string(FieldName) + "' array");
        }
        for (const Maho::FScriptValue& Item : *Arr)
        {
            if (!Item.IsMap()) { return Fail("Archetype entry is not a table"); }
            FArchetypeDef A{};
            A.Handle         = static_cast<FArchetypeHandle>(Archetypes.size());
            A.Key            = CatalogDetail::GetStrField(Item, "key");
            A.DisplayName    = CatalogDetail::GetStrField(Item, "display_name", A.Key);
            A.Kind           = static_cast<ERTSUnitKind>(CatalogDetail::GetIntField(Item, "legacy_kind", 5));
            A.bBuilding      = bBuilding;
            A.bIsRefinery    = CatalogDetail::GetBoolField(Item, "is_refinery", false);
            A.bIsHarvester   = CatalogDetail::GetBoolField(Item, "is_harvester", false);
            A.bHasTurret     = CatalogDetail::GetBoolField(Item, "has_turret", false);
            A.Cost           = static_cast<std::int32_t>(CatalogDetail::GetIntField(Item, "cost", 0));
            A.BuildTimeSec   = (std::max)(0.1f, static_cast<float>(CatalogDetail::GetNumField(Item, "build_time", 1.0)));
            A.MaxHp          = (std::max)(1.0f, static_cast<float>(CatalogDetail::GetNumField(Item, "max_hp", 100.0)));
            A.Speed          = bBuilding ? 0.0f : (std::max)(0.1f, static_cast<float>(CatalogDetail::GetNumField(Item, "speed", 2.5)));
            A.TurnRate       = (std::max)(0.5f, static_cast<float>(CatalogDetail::GetNumField(Item, "turn_rate", 5.0)));
            A.TurretTurnRate = (std::max)(0.5f, static_cast<float>(CatalogDetail::GetNumField(Item, "turret_turn_rate", 5.5)));
            A.SightRadius    = static_cast<std::uint8_t>(std::clamp<std::int64_t>(CatalogDetail::GetIntField(Item, "sight", 6), 1, 20));
            A.Footprint      = static_cast<std::uint8_t>(std::clamp<std::int64_t>(CatalogDetail::GetIntField(Item, "footprint", bBuilding ? 2 : 1), 1, 4));
            A.PowerDelta     = static_cast<std::int16_t>(CatalogDetail::GetIntField(Item, "power_delta", 0));
            A.PopulationCost = static_cast<std::uint8_t>(std::clamp<std::int64_t>(CatalogDetail::GetIntField(Item, "population_cost", 0), 0, 20));
            A.MaxCargo       = (std::max)(0.0f, static_cast<float>(CatalogDetail::GetNumField(Item, "max_cargo", 0.0)));
            A.GatherRate     = (std::max)(0.0f, static_cast<float>(CatalogDetail::GetNumField(Item, "gather_rate", 0.0)));
            A.XpValue        = (std::max)(0.0f, static_cast<float>(CatalogDetail::GetNumField(Item, "xp_value", 100.0)));

            if (A.Key.empty()) { return Fail("Archetype entry missing 'key'"); }
            if (ArchetypeKeyToHandle.contains(A.Key)) { return Fail("Duplicate archetype key: " + A.Key); }

            const std::string ArmorStr = CatalogDetail::GetStrField(Item, "armor", "None");
            if (!CatalogDetail::ParseArmorType(ArmorStr, A.Armor))
            {
                return Fail("Archetype '" + A.Key + "' has unknown armor '" + ArmorStr + "'");
            }
            const std::string CatStr = CatalogDetail::GetStrField(Item, "build_category", bBuilding ? "Building" : "Vehicle");
            if (!CatalogDetail::ParseBuildCategory(CatStr, A.BuildCategory))
            {
                return Fail("Archetype '" + A.Key + "' has unknown build_category '" + CatStr + "'");
            }
            if (!bBuilding)
            {
                const std::string SpeedStr = CatalogDetail::GetStrField(Item, "speed_type", "Track");
                if (!CatalogDetail::ParseSpeedType(SpeedStr, A.SpeedType))
                {
                    return Fail("Unit '" + A.Key + "' has unknown speed_type '" + SpeedStr + "'");
                }
                const std::string LocoStr = CatalogDetail::GetStrField(Item, "locomotor", "Drive");
                if (!CatalogDetail::ParseLocomotorType(LocoStr, A.Locomotor))
                {
                    return Fail("Unit '" + A.Key + "' has unknown locomotor '" + LocoStr + "'");
                }
            }

            const std::string PrimaryWep   = CatalogDetail::GetStrField(Item, "primary_weapon");
            const std::string SecondaryWep = CatalogDetail::GetStrField(Item, "secondary_weapon");
            if (!PrimaryWep.empty())
            {
                A.PrimaryWeapon = FindWeaponByKey(PrimaryWep);
                if (A.PrimaryWeapon == KInvalidHandle)
                {
                    return Fail("Archetype '" + A.Key + "' references unknown primary_weapon '" + PrimaryWep + "'");
                }
            }
            if (!SecondaryWep.empty())
            {
                A.SecondaryWeapon = FindWeaponByKey(SecondaryWep);
                if (A.SecondaryWeapon == KInvalidHandle)
                {
                    return Fail("Archetype '" + A.Key + "' references unknown secondary_weapon '" + SecondaryWep + "'");
                }
            }

            std::vector<std::string> PrereqKeys;
            if (const auto* PrVal = Item.FindMapValue("prerequisites"))
            {
                if (const auto* PrArr = PrVal->TryGetArray())
                {
                    for (const Maho::FScriptValue& Pk : *PrArr)
                    {
                        if (Pk.IsString() && !Pk.AsString().empty())
                        {
                            PrereqKeys.emplace_back(Pk.AsString());
                        }
                    }
                }
            }
            if (!PrereqKeys.empty())
            {
                OutPrereqs.emplace_back(A.Handle, std::move(PrereqKeys));
            }

            ArchetypeKeyToHandle.emplace(A.Key, A.Handle);
            const std::size_t KindIdx = static_cast<std::size_t>(A.Kind);
            if (KindIdx < KindToArchetype.size())
            {
                KindToArchetype[KindIdx] = A.Handle;
            }
            Archetypes.push_back(std::move(A));
        }
        return true;
    }

    std::string                                  DataDirOverride;
    std::string                                  ResolvedDataDir;
    std::unordered_map<std::string, std::string> MemoryScripts;
    bool                                         bBaked = false;
    std::string                                  LastError;

    std::vector<FFactionDef>                     Factions;
    std::vector<FTerrainDef>                     Terrains;
    std::vector<FWarheadDef>                     Warheads;
    std::vector<FProjectileDef>                  Projectiles;
    std::vector<FWeaponDef>                      Weapons;
    std::vector<FArchetypeDef>                   Archetypes;

    std::unordered_map<std::string, FArchetypeHandle>  ArchetypeKeyToHandle;
    std::unordered_map<std::string, FWeaponHandle>     WeaponKeyToHandle;
    std::unordered_map<std::string, FProjectileHandle> ProjectileKeyToHandle;
    std::unordered_map<std::string, FWarheadHandle>    WarheadKeyToHandle;
    std::array<FTerrainHandle, 8>                      TerrainByEnum{ KInvalidHandle, KInvalidHandle, KInvalidHandle, KInvalidHandle, KInvalidHandle, KInvalidHandle, KInvalidHandle, KInvalidHandle };
    std::array<FArchetypeHandle, 32>                   KindToArchetype{};
};

} // namespace ClassicRTS
