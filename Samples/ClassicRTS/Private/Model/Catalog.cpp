#include "Catalog.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <type_traits>

namespace Maho::Skirmish
{
namespace
{
// The importer emits versioned tagged records. Refuse missing, extra and
// malformed columns before exposing the catalog to a gameplay world.
class FRows
{
  public:
    FRows(const std::filesystem::path& Content, const char* File)
        : Stream(Content / File, std::ios::binary), Name(File)
    {
        Check(Stream.is_open(), "cannot open file");
    }

    void Check(bool Ok, std::string_view Reason) const
    {
        if (!Ok) throw std::runtime_error(Name + ":" + std::to_string(LineNumber) + " " + std::string(Reason));
    }

    template <typename... T> void Read(std::string_view Tag, T&... Fields)
    {
        Check(Next(), "missing record " + std::string(Tag));
        Check(Field() == Tag, "expected " + std::string(Tag));
        (ReadField(Fields), ...);
        Check(Offset == std::string::npos, "extra columns");
    }

    void End() { Check(!Next() && !Stream.bad(), "extra records or read error"); }

  private:
    std::ifstream Stream;
    std::string Name, Line;
    std::size_t LineNumber{}, Offset{};

    bool Next()
    {
        while (std::getline(Stream, Line))
        {
            ++LineNumber;
            if (!Line.empty() && Line.back() == '\r') Line.pop_back();
            if (Line.empty() || Line.front() == '#') continue;
            Offset = 0;
            return true;
        }
        return false;
    }

    std::string_view Field()
    {
        Check(Offset != std::string::npos, "missing column");
        const auto Start = Offset;
        const auto End = Line.find('\t', Start);
        Offset = End == std::string::npos ? End : End + 1;
        return std::string_view(Line).substr(Start, End - Start);
    }

    void ReadField(std::string& Value) { Value = Field(); }
    void ReadField(char& Value)
    {
        const auto Text = Field();
        Check(Text.size() == 1, "expected kind");
        Value = Text.front();
    }
    void ReadField(bool& Value)
    {
        const auto Text = Field();
        Check(Text == "0" || Text == "1", "expected 0 or 1");
        Value = Text == "1";
    }
    void ReadField(std::vector<std::string>& Values)
    {
        auto Text = Field();
        while (!Text.empty())
        {
            const auto Pos = Text.find(',');
            Values.emplace_back(Text.substr(0, Pos));
            if (Pos == std::string_view::npos) break;
            Text.remove_prefix(Pos + 1);
        }
    }
    template <typename T, std::size_t N> void ReadField(std::array<T, N>& Values)
    {
        for (auto& V : Values)
            ReadField(V);
    }
    template <typename T> void ReadField(T& Value)
    {
        const auto Text = Field();
        const auto* End = Text.data() + Text.size();
        const auto Result = std::from_chars(Text.data(), End, Value);
        Check(Result.ec == std::errc{} && Result.ptr == End, "invalid numeric field");
        if constexpr (std::is_floating_point_v<T>) Check(std::isfinite(Value), "expected finite value");
    }
};

void ReadRule(FRows& Rows, FRule& R)
{
    Rows.Read("rule", R.Id, R.Name, R.Kind, R.Cost, R.Steps, R.Power, R.Strength, R.Width, R.Height, R.Speed,
              R.SpeedRaw, R.BuildUp, R.Lane, R.Tab, R.TechLevel, R.BuildLimit, R.Storage, R.Ammo, R.Sight,
              R.Adjacent, R.Docks, R.Passengers, R.GuardRange, R.CountryMask, R.Radius, R.SpawnCount, R.SpawnRegen,
              R.SpawnReload, R.PayloadDamage, R.ElitePayloadDamage, R.PayloadWarhead, R.ElitePayloadWarhead,
              R.SellValue, R.RepairCost, R.CashDelay, R.CashAmount, R.IFVMode, R.Air, R.Boat, R.Miner, R.Wall,
              R.Powered, R.AirportBound, R.Payload, R.Amphibious, R.Teleporter, R.Disabled, R.Helipad, R.Engineer,
              R.Turret, R.Crusher, R.Capturable, R.BaseNormal, R.StolenAllied, R.StolenSoviet, R.Deployable,
              R.OpportunityFire, R.SpySat, R.Primary, R.Secondary, R.ElitePrimary, R.EliteSecondary, R.DeathWeapon,
              R.Armor, R.FreeUnit, R.DeploysInto, R.UndeploysInto, R.SuperWeapon, R.SuperWeapon2, R.Factory,
              R.Spawns, R.Prerequisites, R.VeteranAbilities, R.EliteAbilities, R.Weapons, R.EliteWeapons, R.Range,
              R.ComputerSellValue, R.Sellable, R.Repairable, R.Crewed, R.CashStartup, R.Insignificant,
              R.CrateGoodie, R.Trainable, R.Size, R.SizeLimit, R.MaxOccupants, R.Civic, R.CanBeOccupied,
              R.Occupier, R.Organic, R.DeployFire, R.ImmuneToRadiation, R.NeedsEngineer, R.Crushable,
              R.ImmuneToPsionics, R.Selectable, R.SelectableCombatant, R.OwnerMask, R.SaleDuration, R.RevealToAll,
              R.BurstDelays[0], R.BurstDelays[1], R.BurstDelays[2], R.BurstDelays[3],
              R.Agent, R.Spyable, R.Cloakable, R.DisguiseWhenStill, R.Underwater, R.Sensors, R.SensorArray,
              R.DetectDisguise, R.RadarInvisible, R.TrainingAllowed, R.SensorsSight, R.DetectDisguiseRange,
              R.GapRadiusInCells, R.DeployTank, R.TickTank, R.Hospital, R.Overpowerable,
              R.Parasiteable, R.UnitRepair, R.BalloonHover, R.ServiceAmphibious, R.UnitRepairCost,
              R.SelfHealing, R.ExitX, R.ExitY, R.GDIBarracks, R.WeaponsFactory, R.Accelerates,
              R.C4, R.PreventAttackMove, R.MoveToShroud, R.HasPrimaryEntry);
    Rows.Check(R.UnitRepairCost >= 0 &&
                   (R.UnitRepairCost > 0) == (R.Kind == 'V' && !R.Air && !R.BalloonHover),
               "invalid vehicle repair cost");
    Rows.Check(!R.TickTank || (R.DeployTank && R.Kind == 'B' && !R.UndeploysInto.empty()),
               "invalid deployed vehicle");
    Rows.Check(R.SensorsSight >= 0 && R.DetectDisguiseRange >= 0 && R.GapRadiusInCells >= 0,
               "invalid sensor range");
    Rows.Check(R.Size > 0 && R.SizeLimit > 0 && R.Passengers <= 12 && R.MaxOccupants <= 12,
               "invalid transport capacity");
    R.Building = R.Kind == 'B';
    R.Foot = R.Kind == 'I';
    R.InfantryFactory = R.Factory == "InfantryType";
    Rows.Check(!R.Id.empty() && !R.Name.empty() &&
                   std::string_view("BIVA").find(R.Kind) != std::string_view::npos && R.Cost >= 0 &&
                   R.Strength > 0 && R.Width > 0 && R.Height > 0 && R.Speed >= 0 && R.Radius > 0 &&
                   R.CountryMask >= 0 && R.CountryMask < 512 && R.OwnerMask >= 0 && R.OwnerMask < 512 &&
                   R.SaleDuration >= 0,
               "invalid object data");
    Rows.Check(R.Payload ? R.Lane == -1 && R.Tab == -1 : R.Lane >= 0 && R.Lane < 6 && R.Tab >= 0 && R.Tab < 4,
               "invalid production lane");
}
} // namespace

void FCatalog::ReadPointers()
{
    FRows List(ContentRoot, "pointers.tsv");
    int Version{}, Count{}, Capacity{};
    List.Read("pointers", Version, Count, Capacity);
    List.Check(Version == 1 && Count >= 79 && Count <= 65535 && Capacity > 0 && Capacity <= 65535 &&
                   Capacity % 15 == 0,
               "invalid pointer table");
    Pointers.reserve(Count);
    for (int I = 0; I < Count; ++I)
    {
        int Id{};
        auto& P = Pointers.emplace_back();
        List.Read("pointer", Id, P.Frame, P.Count, P.Period, P.Radar, P.HotX, P.HotY);
        List.Check(Id == I && P.Count > 0 && P.Count <= Capacity && P.Frame >= 0 && P.Frame <= Capacity - P.Count &&
                       P.Radar >= -1 && P.Radar <= Capacity - P.Count && P.Period >= 0 && P.Period <= 65535 &&
                       P.HotX >= 0 && P.HotX <= 55 && P.HotY >= 0 && P.HotY <= 43,
                   "invalid pointer record");
    }
    List.End();
}

void FCatalog::ReadMapList()
{
    FRows List(ContentRoot / "Maps", "index.tsv");
    int Version{}, Count{};
    List.Read("maps", Version, Count);
    List.Check(Version == 1 && Count > 0 && Count <= 512, "invalid map count or version");
    std::set<std::string> Codes;
    for (int I = 0; I < Count; ++I)
    {
        auto& M = Maps.emplace_back();
        List.Read("entry", M.Code, M.Name, M.Zone, M.Capacity, M.Width, M.Height, M.DisableYards);
        List.Check(!M.Code.empty() && M.Code.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") ==
                                          std::string::npos &&
                       Codes.insert(M.Code).second && !M.Name.empty() && (I || M.Code == "MP14T2") &&
                       (M.Zone == "tem" || M.Zone == "sno" || M.Zone == "urb") &&
                       M.Capacity >= 2 && M.Capacity <= 8 && M.Width >= 632 && M.Width <= 16384 &&
                       M.Height >= 568 && M.Height <= 16384,
                   "invalid map entry");
    }
    List.End();
}

void FCatalog::ReadGrid(int MapIndex)
{
    const auto& Info = Maps.at(MapIndex);
    const auto File = MapIndex ? Info.Code + ".tsv" : "map.tsv";
    FRows Map(MapIndex ? ContentRoot / "Maps" : ContentRoot, File.c_str());
    Cells.clear();
    Starts.clear();
    Sites.clear();
    Deposits.clear();
    Stride = Rows = MaxLayer = 0;
    int Version{}, CellCount{}, StartCount{}, SiteCount{}, DepositCount{};
    std::string Code;
    Map.Read("map", Version, Code, Width, Height, Bounds.X, Bounds.Y, Bounds.Width, Bounds.Height, CellCount,
             StartCount, SiteCount, DepositCount);
    Map.Check(Version == 2 && Code == Info.Code && Bounds.Width == Info.Width && Bounds.Height == Info.Height,
              "inconsistent map index");
    Map.Check(Width > 0 && Height > 0 && Bounds.X >= 0 && Bounds.Y >= 0 && Bounds.Width > 0 && Bounds.Height > 0 &&
                  Bounds.X <= Width - Bounds.Width && Bounds.Y <= Height - Bounds.Height,
              "invalid bounds");
    Map.Check(CellCount > 0 && CellCount <= 512 * 512 && StartCount == Info.Capacity && SiteCount >= 0 && DepositCount >= 0,
              "invalid counts");
    Cells.reserve(CellCount);
    for (int I = 0; I < CellCount; ++I)
    {
        auto& C = Cells.emplace_back();
        Map.Read("cell", C.X, C.Y, C.Px, C.Py, C.H, C.Ore, C.Walk, C.Build, C.Water, C.Gem, C.Inside, C.Bridge,
                 C.OreFloor, C.Land);
        Map.Check(C.X >= 0 && C.X < 512 && C.Y >= 0 && C.Y < 512 && C.H >= 0 && C.H < 256 && C.Ore >= 0 &&
                      C.Water == (C.Land == 9 && !C.Bridge),
                  "invalid cell");
        Map.Check(C.Px == 30 * (C.X - C.Y) + Width / 2 && C.Py == 15 * (C.X + C.Y - C.H) + 75 - Width / 4,
                  "inconsistent cell projection");
        Map.Check(C.Inside == (C.Px >= Bounds.X && C.Px < Bounds.X + Bounds.Width && C.Py >= Bounds.Y &&
                               C.Py < Bounds.Y + Bounds.Height),
                  "inconsistent map bounds");
        Stride = std::max(Stride, C.X + 1);
        Rows = std::max(Rows, C.Y + 1);
        MaxLayer = std::max(MaxLayer, C.H);
    }
    Grid.assign(Stride * Rows, -1);
    auto Projected = std::make_shared<FSightIndex>();
    Projected->reserve(CellCount);
    for (int I = 0; I < CellCount; ++I)
    {
        const auto& C = Cells[I];
        auto& Index = Grid[C.Y * Stride + C.X];
        Map.Check(Index < 0, "duplicate cell");
        Index = I;
        Projected->emplace_back(SightKey(C), I);
    }
    // The projection is immutable. Sessions copy the physical grid but share
    // this one sorted array, including every tile with a coincident key.
    std::sort(Projected->begin(), Projected->end());
    SightIndex = std::move(Projected);
    for (int I = 0; I < StartCount; ++I)
    {
        int X{}, Y{};
        Map.Read("start", X, Y);
        const auto* C = Cell(X, Y);
        Map.Check(C && C->Inside, "invalid starting cell");
        Starts.push_back(*C);
    }
    const auto ReadSites = [&](std::string_view Tag, int Count, auto& Target) {
        for (int I = 0; I < Count; ++I)
        {
            auto& S = Target.emplace_back();
            if (Tag == "site")
            {
                Map.Read(Tag, S.Id, S.X, S.Y, S.Condition);
                Map.Check(S.Condition >= 0 && S.Condition <= 256, "invalid starting health");
            }
            else
                Map.Read(Tag, S.Id, S.X, S.Y);
            Map.Check(!S.Id.empty() && Cell(S.X, S.Y), "invalid site");
        }
    };
    ReadSites("site", SiteCount, Sites);
    ReadSites("deposit", DepositCount, Deposits);
    Map.End();

    CivicSites.clear();
    FRows Civic(ContentRoot / "Maps", "civic.tsv");
    int Count{}, Images{};
    Civic.Read("civic", Version, Count, Images);
    Civic.Check(Version == 1 && Count >= 0 && Images > 0, "invalid building count or version");
    for (int I = 0; I < Count; ++I)
    {
        FSite Site;
        std::string Scenario;
        Civic.Read("site", Scenario, Site.Id, Site.X, Site.Y, Site.CivicImage, Site.Condition);
        if (Scenario != Code) continue;
        Civic.Check(!Site.Id.empty() && Site.CivicImage >= 0 && Site.CivicImage < Images &&
                        Site.Condition >= 0 && Site.Condition <= 256,
                    "invalid civilian building");
        if (Cell(Site.X, Site.Y)) CivicSites.push_back(Site);
    }
    Civic.End();
}

FCatalog::FCatalog(const std::filesystem::path& Content) : ContentRoot(Content)
{
    ReadPointers();
    ReadMapList();
    ReadGrid(0);
    int Version{};
    FRows Data(Content, "rules.tsv");
    int RuleCount{}, WeaponCount{}, SpecialCount{}, GroupCount{};
    Data.Read("rules", Version, RuleCount, WeaponCount, SpecialCount, GroupCount);
    Data.Check(Version == 15 && RuleCount > 0 && WeaponCount > 0 && SpecialCount > 0 && GroupCount > 0,
               "unsupported version or invalid counts");
    Data.Read("economy", OreValue, GemValue, RepairInterval, RepairStep, MaxDamage, HarvestWait, UnloadWait,
              InitialCash, DefaultFps);
    Data.Read("purifiers", PurifierBonus, VirtualPurifiers);
    Data.Check(PurifierBonus >= 0 && GemValue > OreValue, "invalid ore conversion");
    for (int Count : VirtualPurifiers) Data.Check(Count >= 0, "invalid virtual purifier count");
    Data.Read("computerCashPercent", ComputerCashPercent[0], ComputerCashPercent[1], ComputerCashPercent[2]);
    for (double Bonus : ComputerCashPercent)
        Data.Check(Bonus >= -100 && Bonus <= 10000, "invalid opening cash percentage");
    Data.Read("computer", CreditReserve, PowerSurplus, RepairDelay[0], RepairDelay[1], RepairDelay[2],
              AutoDeployDelay[0], AutoDeployDelay[1], AutoDeployDelay[2], TeamDelay[0], TeamDelay[1], TeamDelay[2]);
    Data.Check(CreditReserve >= 0, "invalid computer reserve");
    for (int I = 0; I < 3; ++I)
        Data.Check(RepairDelay[I] >= 0 && RepairDelay[I] <= 1000 && AutoDeployDelay[I] >= 0 && TeamDelay[I] > 0,
                   "invalid computer timing");
    Data.Read("computerBuild", ComputerBuildTime);
    for (double Multiplier : ComputerBuildTime) Data.Check(Multiplier > 0, "invalid computer build time");
    for (int I = 0; I < int(BasePlan.size()); ++I)
    {
        int Country{};
        Data.Read("basePlan", Country, BasePlan[I]);
        Data.Check(Country == I && !BasePlan[I].empty(), "invalid computer construction plan");
    }
    Data.Read("hospital", HospitalInterval, HospitalStep);
    Data.Check(HospitalInterval > 0 && HospitalStep > 0, "invalid hospital treatment rules");
    Data.Read("unitRepair", UnitRepairInterval);
    Data.Check(UnitRepairInterval > 0, "invalid service interval");
    Data.Read("flight", PlaneReload, LightningSeparation);
    Data.Read("support", PrismType, PrismSupportMax, PrismSupportDuration, PrismSupportDelay, PrismDelay,
              PrismSupportModifier, TeslaPowerMin);
    Data.Check(PrismSupportMax >= 0 && PrismSupportDuration > 0 && PrismSupportDelay > 0 && PrismDelay > 0 &&
                   PrismSupportModifier >= 0 && TeslaPowerMin > 0,
               "invalid tower support rules");
    Data.Read("intelligence", CloakingStages, SpyPowerBlackout, SpyMoneyStealPercent);
    Data.Check(CloakingStages > 0 && SpyPowerBlackout > 0 && SpyMoneyStealPercent >= 0 && SpyMoneyStealPercent <= 1,
               "invalid intelligence rules");
    Data.Check(OreValue > 0 && GemValue > 0 && RepairInterval > 0 && RepairStep > 0 && MaxDamage > 0 &&
                   HarvestWait >= 0 && UnloadWait >= 0 && InitialCash >= 0 && DefaultFps > 0,
               "invalid economy");
    Data.Read("production", BuildSpeed, MultipleFactory, WallMultiplier, PowerPenalty, MinSpeed, MaxSpeed,
              MaximumQueuedObjects, SavourDelay);
    Data.Check(SavourDelay >= 0 && SavourDelay <= 9000, "invalid match delay");
    Data.Check(MaximumQueuedObjects >= 0 && MaximumQueuedObjects < 65536, "invalid queue limit");
    Data.Check(BuildSpeed > 0 && MultipleFactory > 0 && MultipleFactory <= 1 && WallMultiplier > 0 &&
                   PowerPenalty >= 0 && MinSpeed > 0 && MinSpeed <= MaxSpeed && MaxSpeed <= 1,
               "invalid production");
    Data.Read("drops", DropUnit[0], DropCount[0], DropUnit[1], DropCount[1], DropUnit[2], DropCount[2]);
    Data.Read("crew", AlliedCrew, SovietCrew, Engineer, AlliedSurvivorDivisor, SovietSurvivorDivisor);
    int SourceCount{};
    Data.Read("growth", GrowInterval, GrowFraction, SpreadInterval, SpreadFraction, SourceCount);
    Data.Check(GrowInterval > 0 && SpreadInterval > 0 && SourceCount > 0, "invalid mineral growth");
    for (int I = 0; I < SourceCount; ++I)
    {
        std::string Id;
        FDepositRule R;
        Data.Read("source", Id, R.Interval, R.Chance, R.Steps);
        Data.Check(R.Interval > 0 && R.Chance >= 0 && R.Chance <= 1 && R.Steps > 0 &&
                       DepositRules.emplace(Id, R).second, "invalid deposit");
    }
    Data.Read("crates", CrateMinimum, CrateMaximum, CrateRadius, CrateRegen, Harvesters, Refineries, BaseUnits);
    Data.Read("veteran", VeteranRatio, VeteranSpeed, VeteranArmor, VeteranCombat, VeteranSight, VeteranROF, VeteranCap);
    Data.Read("radiation", RadDuration, RadDelay, RadMax, RadFactor, RadSite, RadiationWarheads);
    Data.Check(RadDuration > 0 && RadDelay > 0 && RadMax > 0 && RadFactor > 0, "invalid radiation settings");
    Data.Check(CrateMinimum > 0 && CrateMaximum >= CrateMinimum && CrateRadius > 0 && CrateRegen > 0 &&
                   VeteranRatio > 0 && VeteranArmor > 0 && VeteranCap > 0, "invalid rewards");
    for (auto& R : Rewards)
    {
        Data.Read("reward", R.Name, R.Effect, R.Weight, R.Water, R.Value);
        Data.Check(R.Weight > 0, "invalid crate reward");
    }
    for (auto& F : Factions)
        Data.Read("faction", F.Yard, F.Mcv, F.Inf, F.Tank, F.Power, F.Ref, F.Barr, F.Factory, F.Lab, F.Radar, F.Def,
                  F.Super);
    for (int I = 0; I < GroupCount; ++I)
    {
        std::string Id;
        std::vector<std::string> Names;
        Data.Read("group", Id, Names);
        Data.Check(!Id.empty() && !Names.empty() && Groups.emplace(Id, std::move(Names)).second, "invalid group");
    }
    for (int I = 0; I < SpecialCount; ++I)
    {
        FSpecial S;
        Data.Read("special", S.Id, S.Name, S.Type, S.WeaponType, S.Warhead, S.Recharge, S.Powered, S.Disableable,
                  S.Delay, S.Duration, S.Damage, S.HitDelay, S.ScatterDelay, S.CellSpread);
        Data.Check(!S.Id.empty() && S.Recharge > 0 && Specials.try_emplace(S.Id, std::move(S)).second,
                   "invalid special");
    }
    int WarheadCount{};
    Data.Read("warheads", WarheadCount);
    for (int I = 0; I < WarheadCount; ++I)
    {
        FWeapon W;
        Data.Read("warhead", W.Id, W.Spread, W.PercentAtMax, W.Wall, W.Verses, W.Percent, W.Below,
                  W.Sonic, W.Culling, W.Paralyzes, W.Temporal);
        W.Warhead = W.Id;
        Data.Check(!W.Id.empty() && Warheads.try_emplace(W.Id, std::move(W)).second, "invalid warhead");
    }
    Data.Check(Warheads.contains(RadSite), "invalid radiation warhead");
    for (int I = 0; I < WeaponCount; ++I)
    {
        FWeapon W;
        W.Ordinal = I;
        Data.Read("weapon", W.Id, W.Warhead, W.Projectile, W.Damage, W.Reload, W.Burst, W.Speed, W.RadLevel,
                  W.Range, W.MinimumRange, W.Spread, W.PercentAtMax, W.AA, W.AG, W.Beam, W.Spawner, W.Suicide,
                  W.AreaFire, W.Wall, W.Parasite, W.MindControl, W.Verses, W.RevealsCloak, W.ShrapnelWeapon,
                  W.ShrapnelCount, W.LaserDuration, W.Report, W.AmbientDamage, W.SubjectToWalls, W.SubjectToCliffs);
        if (const auto It = Warheads.find(W.Warhead); It != Warheads.end())
        {
            W.Percent = It->second.Percent;
            W.Below = It->second.Below;
            W.Sonic = It->second.Sonic;
            W.Culling = It->second.Culling;
            W.Paralyzes = It->second.Paralyzes;
            W.Temporal = It->second.Temporal;
        }
        Data.Check(!W.Sonic || (W.Beam && W.AmbientDamage > 0), "invalid sonic weapon");
        Data.Check(!W.Id.empty() && W.Reload > 0 && W.Burst > 0 && W.Speed > 0 && W.ShrapnelCount >= 0 &&
                       W.LaserDuration >= 0 && (!W.ShrapnelCount || !W.ShrapnelWeapon.empty()) &&
                       Weapons.try_emplace(W.Id, std::move(W)).second,
                   "invalid weapon");
    }
    for (const auto& [Id, W] : Weapons)
        Data.Check(W.ShrapnelWeapon.empty() || Weapon(W.ShrapnelWeapon), "unknown shrapnel weapon for " + Id);
    Data.Check(Weapon("AssaultBolt") && Weapon("PrismShot") && Weapon("PrismSupport"), "missing tower weapon");
    for (int I = 0; I < RuleCount; ++I)
    {
        auto& R = Rules.emplace_back();
        ReadRule(Data, R);
        if (R.Id == "GAYARD" || R.Id == "NAYARD") R.Disabled = Maps.front().DisableYards;
        Data.Check(RuleIndices.emplace(R.Id, I).second, "duplicate object");
        Data.Check(R.Steps == (R.Cost > 0 && !R.Payload ? Interval(R) * 54 : 0), "production interval mismatch");
        for (const auto* Id : {&R.Primary, &R.Secondary, &R.ElitePrimary, &R.EliteSecondary, &R.DeathWeapon})
            Data.Check(Id->empty() || Weapon(*Id), "unknown weapon " + *Id);
        if (const auto* W = Weapon(R.Primary); W && R.Range > 0)
        {
            R.Damage = W->Damage;
            R.Reload = W->Reload;
            R.Burst = W->Burst;
            R.AA = W->AA;
            R.AG = W->AG;
        }
        if (!R.SuperWeapon.empty())
        {
            const auto* S = Special(R.SuperWeapon);
            Data.Check(S != nullptr, "unknown special");
            R.Recharge = S->Recharge;
        }
        Data.Check(R.SuperWeapon2.empty() || Special(R.SuperWeapon2), "unknown secondary special");
    }
    for (auto& Tabs : ProductionOrder)
    {
        std::vector<std::string> Ids;
        Data.Read("layout", Ids);
        std::vector<bool> Seen(Rules.size());
        for (const auto& Id : Ids)
        {
            const auto* Rule = Find(Id);
            Data.Check(Rule && !Rule->Payload, "invalid production layout entry " + Id);
            const int Type = int(Rule - Rules.data());
            Data.Check(!Seen[Type], "duplicate production layout entry " + Id);
            Seen[Type] = true;
            Tabs.at(Rule->Tab).push_back(Type);
        }
        for (std::size_t I = 0; I < Rules.size(); ++I)
            Data.Check(Seen[I] || Rules[I].Payload || Rules[I].Civic, "missing production layout entry " + Rules[I].Id);
    }
    Data.Check(Find(PrismType) && Find(PrismType)->Building, "invalid prism tower");
    Data.Check(Find(AlliedCrew) && Find(SovietCrew) && Find(Engineer) && AlliedSurvivorDivisor > 0 &&
                   SovietSurvivorDivisor > 0,
               "invalid building crew");
    Data.End();
    for (const auto& R : Rules)
    {
        for (const auto& Id : R.Prerequisites)
            Data.Check(Find(Id) || Groups.contains(Id), "unknown prerequisite " + Id);
        for (const auto* Id : {&R.FreeUnit, &R.Spawns, &R.UndeploysInto})
            Data.Check(Id->empty() || Find(*Id), "unknown spawn " + *Id);
        // The web project consults DeploysInto for construction vehicles only.
        if (R.Id.ends_with("MCV")) Data.Check(Find(R.DeploysInto), "unknown construction yard");
    }
    for (const auto& F : Factions)
        for (const auto* Id : {&F.Yard, &F.Mcv, &F.Inf, &F.Tank, &F.Power, &F.Ref, &F.Barr, &F.Factory, &F.Lab,
                               &F.Radar, &F.Def, &F.Super})
            Data.Check(Find(*Id), "unknown faction object " + *Id);
    for (const auto& [Group, Ids] : Groups)
        for (const auto& Id : Ids)
            Data.Check(Find(Id), "unknown group member " + Group + "/" + Id);
    for (const auto& S : Sites)
        Data.Check(Find(S.Id), "unknown neutral site " + S.Id);
    for (const auto& Id : DropUnit)
        Data.Check(Find(Id), "unknown airborne infantry " + Id);
}

const FCell* FCatalog::Cell(int X, int Y) const noexcept
{
    if (X < 0 || Y < 0 || X >= Stride || Y >= Rows) return nullptr;
    const auto Index = Grid[Y * Stride + X];
    return Index < 0 ? nullptr : &Cells[Index];
}

const FCell* FCatalog::Ground(int Px, int Py) const noexcept
{
    // world.js groundAt. Higher layers win ties. JavaScript rounds half
    // integers toward +infinity, including negative grid coordinates.
    const double X = Px / 30.0 - Width / 60.0;
    const double Y = (Py - 75.0) / 15.0 + Width / 60.0;
    const FCell* Best = nullptr;
    double Distance = std::numeric_limits<double>::infinity();
    for (int H = MaxLayer; H >= 0; --H)
    {
        const auto* C = Cell(static_cast<int>(std::floor((Y + H + X) * .5 + .5)),
                             static_cast<int>(std::floor((Y + H - X) * .5 + .5)));
        if (!C) continue;
        const double Score = std::abs(double(C->Px) - Px) + 2 * std::abs(double(C->Py) - Py);
        if (Score < Distance)
        {
            Best = C;
            Distance = Score;
            if (Score == 0) break;
        }
    }
    return Best;
}

const FRule* FCatalog::Find(std::string_view Id) const noexcept
{
    const auto It = RuleIndices.find(Id);
    return It == RuleIndices.end() ? nullptr : &Rules[It->second];
}

const FRule& FCatalog::Rule(std::string_view Id) const
{
    if (const auto* R = Find(Id)) return *R;
    throw std::out_of_range("unknown object " + std::string(Id));
}

const FWeapon* FCatalog::Weapon(std::string_view Id) const noexcept
{
    const auto It = Weapons.find(Id);
    return It == Weapons.end() ? nullptr : &It->second;
}

const FSpecial* FCatalog::Special(std::string_view Id) const noexcept
{
    const auto It = Specials.find(Id);
    return It == Specials.end() ? nullptr : &It->second;
}

static std::size_t ArmorIndex(std::string_view Armor) noexcept
{
    static constexpr std::array<std::string_view, 11> Names{
        "none", "flak", "plate", "light", "medium", "heavy", "wood", "steel", "concrete", "special_1", "special_2"};
    for (std::size_t I = 0; I < Names.size(); ++I)
        if (Armor == Names[I]) return I;
    return Names.size();
}

double FWeapon::Versus(std::string_view Armor) const noexcept
{
    const auto I = ArmorIndex(Armor);
    return I < Verses.size() ? Verses[I] : 1;
}

int FWeapon::WarheadDamage(int Amount, std::string_view Armor, int Distance256, int MaxDamage) const noexcept
{
    const int Radius = int(Spread * 256);
    if (Distance256 && Radius)
    {
        // combat.js positiveSingleDown stores the edge damage as binary32
        // rounded downward, then interpolates in binary64.
        const double Product = double(Amount) * PercentAtMax;
        float Edge = float(Product);
        if (Edge > Product) Edge = std::nextafter(Edge, 0.f);
        Amount = int((double(Amount) - Edge) * (Radius - Distance256) / Radius + Edge);
    }
    if (Amount <= 0) return 0;
    const auto I = ArmorIndex(Armor);
    if (I == Verses.size()) return std::min(Amount, MaxDamage);
    if (Percent[I] > 0)
    {
        const auto Hit = (std::int64_t(Amount) * Percent[I] - int(Below[I])) / 100;
        return int(std::min<std::int64_t>(MaxDamage, Hit));
    }
    return int(std::min(double(MaxDamage), Amount * Verses[I]));
}

int FCatalog::Interval(const FRule& R, int Capacity, int Drain, int Facilities, double BuildTime) const
{
    if (!std::isfinite(BuildTime) || BuildTime <= 0) throw std::invalid_argument("invalid build time");
    const double Ratio = Drain > 0 ? double(Capacity) / Drain : 1;
    const double Rate = Ratio >= 1 ? 1 : std::clamp(1 - (1 - Ratio) * PowerPenalty, MinSpeed, MaxSpeed);
    double Duration = std::trunc(R.Cost * BuildSpeed * .9);
    Duration = std::trunc(std::trunc(Duration * BuildTime) / Rate);
    for (int I = 1; I < Facilities && Duration > 0; ++I)
        Duration = std::trunc(Duration * MultipleFactory);
    if (R.Wall) Duration = std::trunc(Duration * WallMultiplier);
    return static_cast<int>(std::clamp(std::floor(Duration / 54), 1.0, 255.0));
}
} // namespace Maho::Skirmish
