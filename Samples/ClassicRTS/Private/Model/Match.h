#pragma once

#include "Model/Catalog.h"
#include <array>
#include <deque>
#include <set>
#include <string_view>
#include <vector>

namespace Maho::Skirmish
{
struct FOptions
{
    int Country = 7, Enemy = 8, Cash = 10000, Units = 2, Level = 1;
    bool Super = true;
    bool Crates = true;
    unsigned Seed{1};
    int MapIndex{};
    bool Fast = true, Redeploy = true;
};
inline int FactionIndex(int Country)
{
    return Country == 7 ? 0 : Country < 5 ? 1 : 2;
}

// Maho components must be trivially copyable. The largest transport in
// the imported rules has 12 seats. Catalog loading validates that bound.
struct FPassengers
{
    std::array<int, 12> Ids{};
    int Count{};
    [[nodiscard]] bool empty() const { return !Count; }
    [[nodiscard]] int size() const { return Count; }
    [[nodiscard]] int operator[](int I) const { return Ids.at(I); }
    auto begin() const { return Ids.begin(); }
    auto end() const { return Ids.begin() + Count; }
};
// The Web source numbers headings clockwise from east. The imported atlas starts at north.
inline constexpr int AtlasHeading(int EastBased) { return (EastBased + 4) & 15; }
struct FPrismCharge
{
    int Target{}, Providers{}, Left{};
    float X{}, Y{}; // copied relay endpoint or forced ground point
    bool Active{}, Relay{};
};
// The factory clock outlives the ride through the door. Keep the bay on
// the building and movement on the unit, using serials across ECS moves.
struct FBay
{
    int Vehicle{}, Phase{}, Next{}, Opened{}, Ready{};
};
struct FEgress
{
    int Plant{}, Heading{}, Retry{}, Apron{-1}, Speed{}, Index{}, Budget{};
    bool Redirect{}, Started{}, AtRally{}, Track{}, HasStep{};
    float StepX{}, StepY{};
};
struct FActor
{
    int Serial{}, Team{}, Type{}, HP{}, Build{}, Direction{AtlasHeading(7)}, Cargo{}, Cooldown{}, Shield{};
    float X{}, Y{};
    bool Repair{};
    int CargoValue{}, Ammo{-1};
    bool Moving{};
    int LastSightCell{-1};
    int Selling{}, LastUsed{-1};
    int Gun{-1};
    bool Span{};
    bool Consumed{};
    float SpeedBonus{1}, ArmorBonus{1}, PowerBonus{1};
    double Experience{}; // transformation rescales XP by the two purchase prices
    int Rally{-1};
    bool Primary{};
    int CivicImage{-1}, Riding{}, Taken{}, IFVMode{}, NextSoldier{};
    FPassengers Passengers;
    bool Stance{};
    int DeployAt{-1000};
    int Clearance{-1}, ClearUntil{};
    int LastSightRange{-1};
    int BurstStep{}, BurstTarget{}, BurstWeapon{-1};
    int DisguiseType{-1}, DisguiseTeam{-1}, StillSince{-1}, ExposedUntil{}, FlashUntil{};
    int BoostTarget{}, BoostUntil{}, FiringUntil{};
    bool Overpowered{};
    FPrismCharge Prism;
    int Parasite{}, BiteAt{}, ServiceUntil{};
    bool Unloading{};
    int SpawnFrame{}, PlantRally{}, LiftAt{-1};
    bool WaitingGift{};
    FBay Bay;
    FEgress Egress;
};
struct FOrders
{
    int Target{}, X{}, Y{}, Wait{};
    bool Moving{}, Assault{};
    bool Guard{};
    bool Capture{};
    bool Interact{};
    bool Force{}, Escort{};
    bool Infiltrate{};
};
struct FJob
{
    int Type{}, Step{}, Paid{}, Left{};
    bool Paused{}, Short{};
    int Period{}, Sequence{};
};
struct FHouse
{
    int Color{}, Home{}, StartX{}, StartY{};
    int Country{}, Cash{}, Capacity{}, Drain{}, Income{}, Kills{}, Docks{};
    int Losses{}, Constructed{}, KillPoints{}, Score{}, Purifiers{};
    std::int64_t OrePoints{};
    std::set<std::string, std::less<>> Tech;
    std::array<int, 6> Facilities{};
    std::array<std::deque<FJob>, 6> Queues;
    std::map<std::string, int, std::less<>> Charge;
    std::set<std::string, std::less<>> Suspended;
    bool CrateVision{};
    int FactorySequence{};
    int DefeatFrame{};
    bool Computer{}, UnderAttack{}, Liquidating{}, Recovering{}, AlternatePower{};
    double BuildTime{1.0};
    int RepairThrough{-1}, LastBaseHit{}, LiquidationPoll{};
    int OutageUntil{};
    std::array<bool, 3> Espionage{};
    bool TrainedInfantry{}, TrainedVehicles{};
    [[nodiscard]] bool Powered() const { return !OutageUntil && Capacity >= Drain; }
    [[nodiscard]] int Interval(const FCatalog& Data, const FRule& Rule) const
    {
        return Data.Interval(Rule, Capacity, Drain, Facilities.at(Rule.Lane), BuildTime);
    }
};
struct FEffect
{
    float X{}, Y{};
    int Age{};
    std::string Name;
    std::string Sound;
    float EndX{}, EndY{};
    int Duration{}, Source{}, Target{}, Value{};
};
struct FRadField
{
    float X{}, Y{}, Radius{};
    int Team{}, Level{}, Born{}, End{};
};
struct FSonicWave
{
    int Start{}, Source{}, Target{}, Weapon{};
    double Head{}, Tail{};
    float X{}, Y{}, EndX{}, EndY{};
    bool Released{}, Draining{};
};
struct FView
{
    int Frame{}, Winner{-1};
    std::array<FHouse, 2> Houses;
    std::vector<FActor> Actors;
    std::vector<FActor> Attached;
    std::vector<FSonicWave> Waves;
    std::map<int, FOrders> PlayerOrders;
    std::map<int, std::vector<int>> Waypoints;
    std::map<int, std::vector<int>> DeparturePaths;
    std::map<int, std::vector<unsigned char>> Repeating;
    std::vector<FEffect> Effects;
    // Only mineral cells are tracked. Key = Y * 512 + X.
    std::map<int, int> Minerals;
    std::set<int> SpentGems;
    std::map<int, int> Crates; // cell key to expiration tick
    std::vector<int> DepositFrames; // in catalog order, 0 is idle
    std::vector<FSite> Ruins;
    std::vector<FRadField> Radiation;
    std::vector<unsigned char> Explored;
    std::vector<int> Gaps;
    bool Revealed{};
    [[nodiscard]] bool Known(const FCatalog& Data, const FCell& Cell) const;
    [[nodiscard]] bool Visible(const FCatalog& Data, const FActor& A) const;
    [[nodiscard]] bool VisibleTerrain(const FCatalog& Data, const FActor& A) const;
    [[nodiscard]] bool DisplayActor(const FCatalog& Data, const FActor& A) const;
    [[nodiscard]] bool Concealed(const FCatalog& Data, const FActor& A) const;
    [[nodiscard]] bool Detected(const FCatalog& Data, const FActor& A, int Team) const;
    [[nodiscard]] bool Obscured(const FCatalog& Data, const FActor& A, int Team) const;
    [[nodiscard]] int RadarTeam(const FCatalog& Data, const FActor& A) const;
    std::string Message;
    int MessageUntil{};
};
inline int Key(int X, int Y)
{
    return Y * 512 + X;
}
const FActor* Actor(const FView& View, int Serial);
int ScaleByHealth(int HP, int Full, int Output);
bool BareBeach(const FCell& Cell);
bool Traversable(const FRule& Unit, const FCell* Cell);
bool HospitalPatient(const FCatalog& Data, const FActor& Patient, const FActor& Building);
bool TreatPatient(const FCatalog& Data, FActor& Patient, FOrders& Order, FActor& Building);
bool ServicePair(const FCatalog& Data, const FActor& Vehicle, const FActor& Building);
bool CanRedeem(const FCatalog& Data, const FActor& A, const FOrders& Job, const FActor* Facility);
bool CanSell(const FCatalog& Data, const FView& View, const FActor& A);
bool CanMend(const FCatalog& Data, const FActor& Source, const FActor& Target);
bool CanReleaseByWave(const FCatalog& Data, const FActor& Source, const FActor& Target);
bool CanInteract(const FCatalog& Data, const FActor& Unit, const FActor& Target);
std::string_view TurretWeapon(const FRule& Type, const FActor& Actor, bool Elite);
bool Available(const FCatalog& Data, const FView& View, const FOptions& Options, int Team, int Type);
std::vector<int> ProductionList(const FCatalog& Data, const FView& View, const FOptions& Options, int Team, int Tab);
struct FPlotTile
{
    const FCell* Cell{}; // null for the part of a footprint beyond the map grid
    std::string_view Reason; // empty for an available cell
};
std::vector<FPlotTile> InspectPlot(const FCatalog& Data, const FView& View, int Team, int Type, int X, int Y,
                                  int Ignore = 0);
bool CanPlace(const FCatalog& Data, const FView& View, int Team, int Type, int X, int Y, int Ignore = 0);
std::vector<const FCell*> WallSpan(const FCatalog& Data, const FView& View, int Team, int Type, int X, int Y);
std::string MatchDuration(int Frame);
std::array<int, 2> ScoreOrder(const FView& View);
bool SurrenderAvailable(const FView& View);
enum class EAction
{
    Deploy,
    Order,
    Hold,
    Place,
    Move,
    AttackMove,
    Attack,
    Sell,
    Repair,
    Strike,
    Assault,
    Guard,
    Primary,
    Rally,
    QueueMove,
    QueueAttack,
    QueueAttackMove,
    Stop,
    ForceAttack,
    QueueForceAttack,
    Patrol,
    QueuePatrol,
    Surrender,
    // Computer commands are never accepted as player replay input.
    GuardArmor,
    EnableComputer,
    ManageEconomy,
    BuildBase
};
struct FCommand
{
    EAction Action{};
    int Team{}, Subject{}, Type{}, X{}, Y{}, Target{};
    std::string Special;
    int Quantity{1}; // One Order/Hold gesture. Shift requests up to five matching jobs.
    bool Planned{}, RouteStart{}, Loop{};
};
} // namespace Maho::Skirmish
