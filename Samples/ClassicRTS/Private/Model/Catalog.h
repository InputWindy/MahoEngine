#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::Skirmish
{
// Coordinates are in map cells or unscaled terrain pixels. Ore is the initial
// number of harvests. Mutating a match never mutates this catalog.
struct FCell
{
    int X{}, Y{}, Px{}, Py{}, H{}, Ore{};
    bool Walk{}, Build{}, Water{}, Gem{};
    bool Inside{}, Bridge{}, OreFloor{};
    int Land{};
};

struct FBounds
{
    int X{}, Y{}, Width{}, Height{};
};
struct FPointerArt
{
    // Period is in 16 ms ticks (zero holds the first frame). Radar -1 uses Frame.
    int Frame{}, Count{}, Period{}, Radar{}, HotX{}, HotY{};
};
struct FMapInfo
{
    std::string Code, Name, Zone;
    int Capacity{}, Width{}, Height{}; // Width and height of the playable terrain crop in pixels
    bool DisableYards{};
};
struct FSite
{
    std::string Id;
    int X{}, Y{};
    int CivicImage{-1}, Condition{256};
};
struct FFaction
{
    std::string Yard, Mcv, Inf, Tank, Power, Ref, Barr, Factory, Lab, Radar, Def, Super;
};
struct FDepositRule
{
    int Interval{}, Steps{};
    float Chance{};
};
struct FReward
{
    std::string Name, Effect;
    int Weight{};
    bool Water{};
    float Value{};
};

struct FWeapon
{
    std::string Id, Warhead, Projectile;
    int Damage{}, Reload{}, Burst{}, Speed{}, RadLevel{};
    float Range{}, MinimumRange{}, Spread{}, PercentAtMax{};
    bool AA{}, AG{}, Beam{}, Spawner{}, Suicide{}, AreaFire{}, Wall{}, Parasite{}, MindControl{};
    bool RevealsCloak{true};
    std::array<double, 11> Verses{};
    std::array<int, 11> Percent{};
    std::array<bool, 11> Below{};
    int Ordinal{-1};
    // Shrapnel settings come from this weapon's projectile. The visible
    // link lifetime comes from the child weapon when a shot splits.
    std::string ShrapnelWeapon, Report;
    int ShrapnelCount{}, LaserDuration{};
    int AmbientDamage{};
    bool Sonic{}, Culling{}, Paralyzes{};
    bool SubjectToWalls{}, SubjectToCliffs{}, Temporal{};
    [[nodiscard]] double Versus(std::string_view Armor) const noexcept;
    [[nodiscard]] int WarheadDamage(int Amount, std::string_view Armor, int Distance256, int MaxDamage) const noexcept;
};

struct FSpecial
{
    std::string Id, Name, Type, WeaponType, Warhead;
    int Recharge{}, Delay{}, Duration{}, Damage{}, HitDelay{}, ScatterDelay{}, CellSpread{};
    bool Powered{}, Disableable{};
};

struct FRule
{
    std::string Id, Name;
    char Kind{}; // B building, I infantry, V vehicle, A aircraft
    int Cost{}, Steps{}, Power{}, Strength{}, Width{}, Height{};
    // Steps is 54 production intervals at full power with one factory.
    // Speed is cells per simulation tick. Reload, BuildUp and Recharge are ticks.
    float Speed{}, Range{};
    int Damage{}, Reload{}, Burst{}, SpeedRaw{}, BuildUp{};
    int Lane{}, Tab{}, TechLevel{}, BuildLimit{}, Storage{}, Ammo{}, Sight{}, Adjacent{};
    int Recharge{}, Docks{}, Passengers{}, GuardRange{}, CountryMask{};
    int SpawnCount{}, SpawnRegen{}, SpawnReload{}, PayloadDamage{}, ElitePayloadDamage{};
    int SellValue{}, RepairCost{}, CashDelay{}, CashAmount{}, IFVMode{};
    int ComputerSellValue{};
    bool Sellable{}, Repairable{}, Crewed{};
    int CashStartup{};
    bool Insignificant{}, CrateGoodie{}, Trainable{};
    int Size{}, SizeLimit{}, MaxOccupants{};
    bool Civic{}, CanBeOccupied{}, Occupier{}, Organic{}, DeployFire{};
    bool ImmuneToRadiation{}, NeedsEngineer{}, Crushable{}, ImmuneToPsionics{};
    bool Selectable{true}, SelectableCombatant{}, RevealToAll{};
    bool Agent{}, Spyable{}, Cloakable{}, DisguiseWhenStill{}, Underwater{};
    bool Sensors{}, SensorArray{}, DetectDisguise{}, RadarInvisible{}, TrainingAllowed{true};
    int SensorsSight{}, DetectDisguiseRange{}, GapRadiusInCells{};
    bool DeployTank{}, TickTank{}, Hospital{}, Overpowerable{};
    bool Parasiteable{true}, UnitRepair{}, BalloonHover{}, SelfHealing{};
    bool ServiceAmphibious{}; // MovementZone == Amphibious, narrower than pathfinding eligibility
    int UnitRepairCost{};
    int ExitX{}, ExitY{}; // signed plant exit offsets in 1/256 of a cell
    bool GDIBarracks{}, InfantryFactory{}, WeaponsFactory{}, Accelerates{true};
    bool C4{}, PreventAttackMove{}, MoveToShroud{true}, HasPrimaryEntry{};
    int OwnerMask{}, SaleDuration{};
    std::array<int, 4> BurstDelays{-1, -1, -1, -1};
    float Radius{};
    bool Building{}, Foot{}, Air{}, Boat{}, Miner{}, Wall{}, Powered{}, AirportBound{};
    bool AA{}, AG{}, Payload{}, Amphibious{}, Teleporter{}, Disabled{};
    bool Helipad{}, Engineer{}, Turret{}, Crusher{}, Capturable{}, BaseNormal{};
    bool StolenAllied{}, StolenSoviet{}, Deployable{}, OpportunityFire{}, SpySat{};
    std::string Primary, Secondary, ElitePrimary, EliteSecondary, DeathWeapon, Armor;
    std::string FreeUnit, DeploysInto, UndeploysInto, SuperWeapon, SuperWeapon2, Factory, Spawns;
    std::string PayloadWarhead, ElitePayloadWarhead;
    std::vector<std::string> Prerequisites, VeteranAbilities, EliteAbilities, Weapons, EliteWeapons;

    // Country indices follow the web source. Tech, queues, capacity and map
    // restrictions are independent of this owner/required/forbidden check.
    [[nodiscard]] bool Allows(int Country) const noexcept
    {
        return Country >= 0 && Country < 9 && (CountryMask & (1 << Country)) != 0;
    }
};

class FCatalog
{
  public:
    explicit FCatalog(const std::filesystem::path& Content);
    [[nodiscard]] static FCatalog QuickStart();
    void LoadMap(int Index);
    [[nodiscard]] std::vector<std::uint8_t> ReadTerrain(int Index) const;
    std::vector<FMapInfo> Maps;
    std::vector<FPointerArt> Pointers;
    int LoadedMapIndex{};
    [[nodiscard]] const FCell* Cell(int X, int Y) const noexcept;
    [[nodiscard]] const FCell* Ground(int Px, int Py) const noexcept;
    [[nodiscard]] int SightRadius(const FRule& Rule, bool Enhanced) const noexcept;
    void RevealGround(const FCell& Origin, int Radius, std::vector<unsigned char>& Explored) const;
    [[nodiscard]] bool Inside(const FCell& C) const noexcept { return C.Inside; }
    [[nodiscard]] const FRule* Find(std::string_view Id) const noexcept;
    [[nodiscard]] const FRule& Rule(std::string_view Id) const;
    [[nodiscard]] const FWeapon* Weapon(std::string_view Id) const noexcept;
    [[nodiscard]] const FSpecial* Special(std::string_view Id) const noexcept;
    [[nodiscard]] int Interval(const FRule& R, int Capacity = 0, int Drain = 0, int Facilities = 1,
                               double BuildTime = 1.0) const;

    int Width{}, Height{};
    FBounds Bounds{};
    std::vector<FCell> Cells, Starts;
    std::vector<FSite> Sites, Deposits, CivicSites;
    std::vector<FRule> Rules;
    std::array<FFaction, 3> Factions; // China, Allies, Soviets
    std::array<std::array<std::vector<int>, 4>, 9> ProductionOrder; // country, tab, rule indices
    std::map<std::string, std::vector<std::string>, std::less<>> Groups;
    int OreValue{}, GemValue{}, RepairInterval{}, RepairStep{}, MaxDamage{};
    double PurifierBonus{};
    std::array<int, 3> VirtualPurifiers{}; // easy, normal, hard
    int MaximumQueuedObjects{};
    int SavourDelay{};
    int HarvestWait{}, UnloadWait{}, InitialCash{}, DefaultFps{};
    std::array<double, 3> ComputerCashPercent{};
    int CreditReserve{}, PowerSurplus{};
    std::array<float, 3> RepairDelay{};
    std::array<int, 3> AutoDeployDelay{}, TeamDelay{};
    std::array<double, 3> ComputerBuildTime{};
    std::array<std::vector<std::string>, 9> BasePlan;
    int HospitalInterval{}, HospitalStep{}, UnitRepairInterval{};
    int PlaneReload{}, LightningSeparation{};
    std::string PrismType;
    int PrismSupportMax{}, PrismSupportDuration{}, PrismSupportDelay{}, PrismDelay{}, TeslaPowerMin{};
    double PrismSupportModifier{}; // additive damage factor per supporting tower
    int CloakingStages{}, SpyPowerBlackout{};
    double SpyMoneyStealPercent{};
    std::string AlliedCrew, SovietCrew, Engineer;
    int AlliedSurvivorDivisor{}, SovietSurvivorDivisor{};
    int GrowInterval{}, SpreadInterval{}, CrateMinimum{}, CrateMaximum{}, CrateRegen{};
    int VeteranRatio{}, VeteranCap{};
    float GrowFraction{}, SpreadFraction{}, CrateRadius{};
    float VeteranSpeed{}, VeteranArmor{}, VeteranCombat{}, VeteranSight{}, VeteranROF{};
    std::map<std::string, FDepositRule, std::less<>> DepositRules;
    std::array<FReward, 8> Rewards;
    std::vector<std::string> Harvesters, Refineries, BaseUnits;
    int RadDelay{}, RadMax{};
    double RadDuration{}, RadFactor{};
    std::string RadSite;
    std::vector<std::string> RadiationWarheads;
    std::array<std::string, 3> DropUnit; // China and Soviets, Allies, US
    std::array<int, 3> DropCount{};
    std::map<std::string, FWeapon, std::less<>> Weapons;
    std::map<std::string, FWeapon, std::less<>> Warheads;
    std::map<std::string, FSpecial, std::less<>> Specials;

  private:
    FCatalog() = default;
    std::filesystem::path ContentRoot;
    void ReadPointers();
    void ReadMapList();
    void ReadGrid(int MapIndex);
    static int SightKey(const FCell& Cell) noexcept;
    using FSightIndex = std::vector<std::pair<int, int>>;
    std::shared_ptr<const FSightIndex> SightIndex;
    int MaxLayer{}, Stride{}, Rows{};
    std::vector<int> Grid;
    std::map<std::string, std::size_t, std::less<>> RuleIndices;
    double BuildSpeed{}, MultipleFactory{}, WallMultiplier{}, PowerPenalty{}, MinSpeed{}, MaxSpeed{};
};
} // namespace Maho::Skirmish
