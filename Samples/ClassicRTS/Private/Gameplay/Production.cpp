#include "Gameplay/Battle.h"
#include "Gameplay/Scoring.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <optional>
#include <set>
#include <utility>

namespace Maho::Skirmish
{
namespace
{
// The two building tabs share one construction yard. Ships and aircraft
// have independent production clocks even though both use the vehicle tab.
bool Supplies(const FRule& Factory, int Lane)
{
    switch (Lane)
    {
    case 0:
    case 1:
        return Factory.Factory == "BuildingType";
    case 2:
        return Factory.Factory == "InfantryType";
    case 3:
        return Factory.Factory == "UnitType" && !Factory.Boat;
    case 4:
        return Factory.Factory == "UnitType" && Factory.Boat;
    case 5:
        return Factory.Helipad;
    default:
        return false;
    }
}

struct FPlantDoor
{
    float X{}, Y{};
    int Facing{}, Apron{-1};
};

// The door is inside the plant. Only the ordinary infantry door uses the
// signed ExitCoord offsets; the alternate rim uses foundation cell centres.
template <class OpenCell, class OpenEdge>
std::optional<FPlantDoor> PlantExit(const FRule& T, const FActor& F, const FRule& Plant,
                                   OpenCell Open, OpenEdge CanLeave)
{
    const int W = Plant.Width, H = Plant.Height;
    const int X = int(std::round(F.X)) - (W - 1) / 2, Y = int(std::round(F.Y)) - (H - 1) / 2;
    const float EX = float(Plant.ExitX) / 256, EY = float(Plant.ExitY) / 256;
    if (!T.Foot)
    {
        if (T.Air) return FPlantDoor{F.X, F.Y, 64};
        if (F.Bay.Vehicle) return {};
        const int ApronX = X + W - 1;
        for (int J = 0; J < H; ++J)
            if (CanLeave(ApronX, Y + J))
                return FPlantDoor{float(X) + EX, float(Y) + EY, 64, Key(ApronX, Y + 1)};
        return {};
    }
    const int Gate = Plant.GDIBarracks ? 1 : 2;
    if (Open(X + Gate, Y + H))
        return FPlantDoor{float(X + std::min(W - 1, Gate)) + EX, float(Y + H - 1) + EY, Gate == 1 ? 128 : 96};

    const auto Rim = [&](int I, int J) -> std::optional<FPlantDoor> {
        if (!Open(X + I, Y + J)) return {};
        const double Angle = std::atan2(2 * I + 1 - W, H - 2 * J - 1);
        const int Facing = (int(std::floor(Angle * 128 / std::numbers::pi + .5)) + 256) % 256;
        return FPlantDoor{float(X + std::clamp(I, 0, W - 1)), float(Y + std::clamp(J, 0, H - 1)), Facing};
    };
    for (int I = 0; I < W; ++I)
        if (auto Door = Rim(I, H)) return Door;
    for (int J = H; J >= 0; --J)
        for (int I : {-1, W})
            if (auto Door = Rim(I, J)) return Door;
    for (int I = 0; I < W; ++I)
        if (auto Door = Rim(I, -1)) return Door;
    if (auto Door = Rim(-1, -1)) return Door;
    return Rim(W, -1);
}

void BeginDeparture(FActor& Unit, const FRule& T, FActor& Plant, const FPlantDoor& Door, bool Move, int Frame)
{
    auto& E = Unit.Egress;
    E.Plant = Plant.Serial;
    E.Redirect = Plant.Rally >= 0 || T.Miner;
    E.Heading = Door.Facing * 256;
    if (Plant.Rally >= 0 && Move && !T.Air) Unit.PlantRally = Plant.Serial;
    if (T.Air) Unit.LiftAt = Frame;
    Unit.Direction = AtlasHeading(((Door.Facing + 8) / 16 + 14) % 16);
    if (Door.Apron < 0) return;
    const int Speed = std::min(255, T.SpeedRaw * 256 / 100);
    E.Track = true;
    E.Apron = Door.Apron;
    E.Speed = T.Accelerates ? Speed >> 1 : Speed;
    Plant.Bay = {.Vehicle = Unit.Serial, .Next = Frame + 1};
}
} // namespace

// world.js scaleByHealth accounts for the truncated, non-dyadic HP
// fraction when an otherwise exact integer output falls one unit short.
int ScaleByHealth(int HP, int Full, int Output)
{
    if (HP >= Full) return Output;
    int Odd = Full;
    while (Odd > 0 && Odd % 2 == 0) Odd /= 2;
    const auto Total = std::int64_t(HP) * Output;
    return int(Total / Full) - int(Total % Full == 0 && HP % Odd != 0);
}

void FBattleFeature::Recount(int Team)
{
    auto& H = World.Houses[Team];
    H.Capacity = H.Drain = H.Docks = H.Purifiers = 0;
    H.Facilities.fill(0);
    H.Tech.clear();
    bool Satellite = false;
    std::set<std::string> Installed;
    for (const auto& A : World.Actors)
    {
        const auto& R = Type(A);
        if (A.Team != Team || A.HP <= 0 || !R.Building || R.TickTank) continue;
        H.Drain += std::max(0, -R.Power);
        if (R.Power > 0) H.Capacity += ScaleByHealth(A.HP, R.Strength, R.Power);
        if (A.Build) continue;
        Satellite |= R.SpySat;
        if (R.Id == "GAOREP") ++H.Purifiers;
        if (R.Helipad) H.Docks += R.Docks;
        for (int Lane = 0; Lane < int(H.Facilities.size()); ++Lane)
            if (Supplies(R, Lane)) ++H.Facilities[Lane];
        H.Tech.emplace(R.Id);
        for (const auto* Id : {&R.SuperWeapon, &R.SuperWeapon2})
        {
            const auto* Spec = Data.Special(*Id);
            if (Spec && (Options.Super || !Spec->Disableable)) Installed.emplace(*Id);
        }
    }
    if (!Team) World.Revealed = H.CrateVision || (H.Powered() && Satellite);
    for (const auto& [Group, Members] : Data.Groups)
        for (const auto& Id : Members)
            if (H.Tech.contains(Id))
            {
                H.Tech.emplace(Group);
                break;
            }
    for (const auto& Id : Installed)
    {
        // A new grant during an outage is suspended until power returns.
        // An existing independent ability continues through subsequent outages.
        const bool Granted = H.Charge.try_emplace(Id, 0).second;
        if (H.Powered())
            H.Suspended.erase(Id);
        else if (Granted || Data.Special(Id)->Powered)
            H.Suspended.insert(Id);
    }
    std::erase_if(H.Charge, [&](const auto& V) { return !Installed.contains(V.first); });
    std::erase_if(H.Suspended, [&](const auto& Id) { return !Installed.contains(Id); });
}

int FBattleFeature::Factory(int Team, const FRule& R) const
{
    int Fallback = 0;
    // Read current components so a sale or primary selection earlier in the
    // same command batch takes effect before another product is ordered.
    const auto& Read = std::as_const(*Registry);
    for (const auto& [Serial, Entity] : Live)
    {
        const auto& A = *Read.GetComponent<FActor>(Entity);
        if (A.Team != Team || A.HP <= 0 || A.Build || A.Selling) continue;
        const auto& Producer = Type(A);
        if (!Producer.Building || !Supplies(Producer, R.Lane) || !(Producer.OwnerMask & R.OwnerMask)) continue;
        if (A.Primary) return Serial;
        Fallback = Serial;
    }
    return Fallback;
}

int FBattleFeature::PlantAt(int X, int Y)
{
    const auto* Tile = Data.Cell(X, Y);
    if (!Tile) return 0;
    // Refresh and new foundations invalidate this lookup. Use ECS rows:
    // the public actor snapshot may still show last frame's buildings.
    if (PlantTiles.empty())
    {
        PlantTiles.assign(Data.Cells.size(), 0);
        for (const auto& [Id, Entity] : Live)
        {
            const auto& A = Get(Id);
            const auto& R = Type(A);
            if (!R.Building || A.HP <= 0 || A.Riding) continue;
            const int Left = int(std::round(A.X)) - (R.Width - 1) / 2;
            const int Top = int(std::round(A.Y)) - (R.Height - 1) / 2;
            for (int I = 0; I < R.Width; ++I)
                for (int J = 0; J < R.Height; ++J)
                    if (const auto* C = Data.Cell(Left + I, Top + J))
                        PlantTiles[std::size_t(C - Data.Cells.data())] = Id;
        }
    }
    const int Id = PlantTiles[std::size_t(Tile - Data.Cells.data())];
    return Id && Live.contains(Id) && Get(Id).HP > 0 ? Id : 0;
}

bool FBattleFeature::PlantOpen(const FRule& T, int X, int Y)
{
    return Traversable(T, Data.Cell(X, Y)) && (T.Air || !PlantAt(X, Y));
}

bool FBattleFeature::PlantLink(const FRule& T, int AX, int AY, int BX, int BY)
{
    if (!PlantOpen(T, BX, BY)) return false;
    if (T.Air) return true;
    const auto* A = Data.Cell(AX, AY);
    if (!A || (!T.Amphibious && std::abs(A->H - Data.Cell(BX, BY)->H) > 1)) return false;
    return AX == BX || AY == BY || !PlantAt(AX, BY) || !PlantAt(BX, AY);
}

namespace
{
// Preserve the old placement for awards from mobile collectors and for
// aircraft with airport reservations. Neither uses a plant departure.
const FCell* NearbyExit(const FCatalog& Data, const FView& World, const FActor& Origin, const FRule& T)
{
    const bool IsStart = Data.Rules[Origin.Type].Id.ends_with("MCV");
    const FCell* Exit = nullptr;
    int Best = 9999;
    for (int DX = -7; DX <= 7; ++DX)
        for (int DY = -7; DY <= 7; ++DY)
        {
            const auto* C = Data.Cell(int(Origin.X) + DX, int(Origin.Y) + DY);
            if (!Traversable(T, C) || (!T.Air && T.Boat != C->Water)) continue;
            const int Score = (DX - 1) * (DX - 1) + (DY - 2) * (DY - 2);
            if (Score >= Best || (IsStart && std::abs(DX) < 4 && std::abs(DY) < 4)) continue;
            bool Occupied = false;
            for (const auto& A : World.Actors)
            {
                if (A.HP <= 0) continue;
                const auto& R = Data.Rules[A.Type];
                const int AX = int(std::round(A.X)) - (R.Width - 1) / 2,
                          AY = int(std::round(A.Y)) - (R.Height - 1) / 2;
                if (C->X >= AX && C->X < AX + R.Width && C->Y >= AY && C->Y < AY + R.Height)
                {
                    Occupied = true;
                    break;
                }
            }
            if (!Occupied)
            {
                Exit = C;
                Best = Score;
            }
        }
    return Exit;
}

// Clone vats, refineries and naval yards have no door track. Expand outward
// by connected layers and take the nearest free cell in the first usable layer.
template <class EachLink, class CanLeave>
const FCell* ProductionExit(const FCatalog& Data, const FActor& Origin, const FRule& R,
                            const std::set<int>& Occupied, EachLink Links, CanLeave HasExit)
{
    const FCell* Exit = nullptr;
    std::set<int> Seen;
    std::vector<const FCell*> Pending;
    const auto Enqueue = [&](int X, int Y) {
        if (Seen.emplace(Key(X, Y)).second) Pending.push_back(Data.Cell(X, Y));
        return false;
    };
    const int Left = int(std::round(Origin.X)) - (R.Width - 1) / 2;
    const int Top = int(std::round(Origin.Y)) - (R.Height - 1) / 2;
    for (int X = Left; X < Left + R.Width; ++X)
        for (int Y = Top; Y < Top + R.Height; ++Y)
            Links(X, Y, Enqueue);
    const bool EastGate = R.Factory == "UnitType" && !R.Boat;
    const float GX = Origin.X + (EastGate ? float((R.Width + 1) / 2) : 1.f);
    const float GY = Origin.Y + (EastGate ? 0.f : 2.f);
    std::size_t Cursor = 0;
    while (!Exit && Cursor < Pending.size())
    {
        const auto End = Pending.size();
        float Best = 0;
        while (Cursor < End)
        {
            const auto* C = Pending[Cursor++];
            if (!Occupied.contains(Key(C->X, C->Y)) && HasExit(C->X, C->Y))
            {
                const float D = std::hypot(C->X - GX, C->Y - GY);
                if (!Exit || D < Best)
                {
                    Exit = C;
                    Best = D;
                }
            }
            if (!Exit && std::hypot(C->X - Origin.X, C->Y - Origin.Y) <= R.Radius + 4)
                Links(C->X, C->Y, Enqueue);
        }
    }
    return Exit;
}

// A rally point can become blocked while a unit is being built. Use the
// same five-cell search and occupancy penalty as orders.js command/free.
template <class OpenCell>
const FCell* FreeRally(const FCatalog& Data, int X, int Y, const std::set<int>& Occupied, OpenCell Open)
{
    const FCell* Best = nullptr;
    double Distance = 0;
    for (int I = X - 5; I <= X + 5; ++I)
        for (int J = Y - 5; J <= Y + 5; ++J)
        {
            if (!Open(I, J)) continue;
            const double D = std::hypot(I - X, J - Y) + (Occupied.contains(Key(I, J)) ? 8 : 0);
            if (!Best || D < Distance)
            {
                Best = Data.Cell(I, J);
                Distance = D;
            }
        }
    return Best;
}
} // namespace

bool FBattleFeature::Launch(int Team, int Id, int Source, bool Produced)
{
    if (Id < 0 || !Live.contains(Source)) return false;
    const FActor Origin = Get(Source);
    const auto& R = Type(Origin);
    const auto& T = Data.Rules.at(Id);
    const bool FromPlant = T.Foot ? R.InfantryFactory : !R.Boat && R.WeaponsFactory && T.Kind == 'V';
    // Cell adjacency in world.js is X-major. It also resolves distance ties.
    const auto Links = [&](int X, int Y, const auto& Visit) {
        for (int I = X - 1; I <= X + 1; ++I)
            for (int J = Y - 1; J <= Y + 1; ++J)
                if ((I != X || J != Y) && PlantLink(T, X, Y, I, J) && Visit(I, J)) return true;
        return false;
    };
    const auto HasExit = [&](int X, int Y) { return T.Air || Links(X, Y, [](int, int) { return true; }); };
    const auto Open = [&](int X, int Y) { return PlantOpen(T, X, Y) && HasExit(X, Y); };
    const auto Occupied = [&](bool IncludeAir) {
        std::set<int> Cells;
        for (const auto& [Serial, Entity] : Live)
        {
            const auto& A = Get(Serial);
            if (A.HP > 0 && !A.Riding && !Type(A).Building && (IncludeAir || !Type(A).Air))
                Cells.emplace(Key(int(std::round(A.X)), int(std::round(A.Y))));
        }
        return Cells;
    };
    std::optional<FPlantDoor> Door;
    const FCell* Exit = nullptr;
    if (FromPlant)
    {
        Door = PlantExit(T, Origin, R, Open, [&](int X, int Y) { return Links(X, Y, HasExit); });
        if (!Door) return false;
        Exit = Data.Cell(int(std::round(Door->X)), int(std::round(Door->Y)));
    }
    else if (!R.Building || T.Air)
        Exit = NearbyExit(Data, World, Origin, T);
    else
        Exit = ProductionExit(Data, Origin, R, Occupied(false), Links, HasExit);
    if (!Exit) return false;
    FOrders Rally;
    if (Origin.Rally >= 0 && (R.Building || !T.Miner))
    {
        const int X = Origin.Rally % 512, Y = Origin.Rally / 512;
        const bool Harvest = T.Miner && World.Minerals.contains(Origin.Rally);
        const auto* Goal = Data.Cell(X, Y);
        if (R.Building && !Harvest && !PlantOpen(T, X, Y))
            Goal = FreeRally(Data, X, Y, Occupied(true), Open);
        if (Goal) Rally = {0, Goal->X, Goal->Y, 0, !Harvest};
    }
    const int New = Spawn(Team, Id, Exit->X, Exit->Y);
    auto& Unit = Get(New);
    Orders(New) = Rally;
    const auto& H = World.Houses[Team];
    if (Produced && T.TrainingAllowed && ((T.Foot && H.TrainedInfantry) ||
        (T.Kind == 'V' && !T.Boat && !T.Air && !T.Miner && H.TrainedVehicles)))
        Unit.Experience = T.Cost * Data.VeteranRatio;
    if (Door)
    {
        Unit.X = Door->X;
        Unit.Y = Door->Y;
        BeginDeparture(Unit, T, Get(Source), *Door, Rally.Moving, World.Frame);
        World.Actors.back() = Unit;
    }
    return true;
}

// The computer's repair lock controls only the start of another repair.
// Every active building, including player repairs, pays on the same clock.
void VisitBuildingRepair(const FCatalog& Data, FScenarioRandom& Random, FHouse& H, int Team, int Level,
                         int Frame, FActor& A)
{
    const auto& R = Data.Rules[A.Type];
    if (A.Team != Team || Team < 0 || !R.Building || A.HP <= 0 || A.Build || A.Selling) return;
    if (A.HP >= R.Strength)
    {
        A.Repair = false;
        return;
    }
    if (!A.Repair)
    {
        if (!H.Computer || !R.Repairable || R.Civic || H.Cash < Data.CreditReserve ||
            (!R.UndeploysInto.empty() && !R.Id.ends_with("CNST")) || H.RepairThrough >= Frame)
            return;
        // Web fround() precedes a double-precision multiplication and truncation.
        const double Delay = Data.RepairDelay.at(Level - 1);
        const int First = int(225 * Delay), Last = int(1800 * Delay);
        H.RepairThrough = Frame + First + Random.Draw(Last - First + 1);
        A.Repair = true;
    }
    if (Frame % Data.RepairInterval) return;
    if (H.Cash < R.RepairCost)
    {
        A.Repair = false;
        return;
    }
    H.Cash -= R.RepairCost;
    A.HP = std::min(R.Strength, A.HP + Data.RepairStep);
    A.Repair = A.HP < R.Strength;
}

void FBattleFeature::TickBuildings(int Team)
{
    auto& H = World.Houses[Team];
    std::vector<std::pair<int, int>> Delivered;
    std::vector<std::pair<FActor, int>> Evacuations;
    for (const auto& [Id, E] : Live)
    {
        auto& A = Get(Id);
        if (A.Team != Team || !Type(A).Building) continue;
        const auto& R = Type(A);
        if (A.Selling > 0)
        {
            const int Refund = A.Span ? 0 : Team ? R.ComputerSellValue : R.SellValue;
            // A player action between frames is applied on the next tick.
            // Evacuate on the second step, keeping power until actual sale.
            if (R.Crewed && A.Selling == std::max(1, R.SaleDuration - 1))
                Evacuations.emplace_back(A, Refund);
            if (--A.Selling > 0) continue;
            H.Cash += Refund;
            A.Selling = -1; // completed sale, suppress the destruction blast
            A.HP = 0;
            continue;
        }
        if (A.Build > 0)
        {
            if (--A.Build == 0)
            {
                if (!R.FreeUnit.empty()) Delivered.emplace_back(Index(R.FreeUnit), Id);
                if (!Team) Announce("建築已完工");
            }
            continue;
        }
        VisitBuildingRepair(Data, Random, H, Team, Options.Level, World.Frame, A);
        if (R.CashDelay > 0 && World.Frame % R.CashDelay == 0)
        {
            H.Cash += R.CashAmount;
            H.Income += R.CashAmount;
        }
    }
    Refresh();
    for (const auto& [Source, Value] : Evacuations) EvacuateCrew(Source, Value);
    for (auto [Id, Base] : Delivered)
        if (Id >= 0 && !Launch(Team, Id, Base)) Get(Base).WaitingGift = true;
    Recount(Team);
}

void FBattleFeature::Produce(int Team)
{
    auto& H = World.Houses[Team];
    if (H.OutageUntil && H.OutageUntil <= World.Frame) H.OutageUntil = 0;
    // Player placement precedes the house scan. Foundation demand and
    // health-scaled generation count before the next production clock.
    Recount(Team);
    // A blocked FreeUnit is retried before paid lines. Spawn can move an ECS
    // row, so clear the flag through the live serial after delivery.
    for (const auto& [Serial, Entity] : Live)
    {
        const auto& A = Get(Serial);
        if (!A.WaitingGift || A.Team != Team) continue;
        const int Gift = Index(Type(A).FreeUnit);
        if (A.HP <= 0 || A.Selling || Gift < 0 || Launch(Team, Gift, Serial))
            Get(Serial).WaitingGift = false;
    }
    std::array<std::deque<FJob>*, 6> Lines{};
    int Count = 0;
    for (auto& Q : H.Queues)
    {
        if (Q.empty()) continue;
        if (!Q.front().Sequence) Q.front().Sequence = ++H.FactorySequence;
        Lines[Count++] = &Q;
    }
    // The oldest allocated line gets the first chance to spend scarce cash.
    std::sort(Lines.begin(), Lines.begin() + Count, [](const auto* A, const auto* B) {
        return A->front().Sequence < B->front().Sequence;
    });
    for (int I = 0; I < Count; ++I)
    {
        auto& Q = *Lines[I];
        auto& Job = Q.front();
        const auto& R = Data.Rules[Job.Type];
        const int Site = Factory(Team, R);
        if (!Site)
        {
            for (auto& Item : Q)
                H.Cash += Item.Paid;
            Q.clear();
            continue;
        }
        // Completion and delivery occur on different ticks. A blocked unit
        // stays ready until an exit opens, without charging the player again.
        if (Job.Step == 54)
        {
            // A busy bay or completely sealed exit keeps the paid job at 54.
            // The clone vat gets a separate attempt only after this succeeds.
            if (R.Building || !Launch(Team, Job.Type, Site, true)) continue;
            CreditBuild(H); // gifts and additional clones are not factory purchases
            if (R.Foot && H.Tech.contains("NACLON"))
            {
                const auto Clone = std::find_if(World.Actors.begin(), World.Actors.end(), [&](const FActor& A) {
                    return A.Team == Team && A.HP > 0 && !A.Build && Type(A).Id == "NACLON";
                });
                if (Clone != World.Actors.end()) Launch(Team, Job.Type, Clone->Serial, true);
            }
            const int Sequence = Job.Sequence;
            Q.pop_front();
            if (!Q.empty())
            {
                auto& Next = Q.front();
                Next.Sequence = Sequence;
                Next.Left = Next.Period = H.Interval(Data, Data.Rules[Next.Type]);
            }
            if (!Team) Announce("生產完成");
            continue;
        }
        if (Job.Paused || --Job.Left > 0) continue;
        if (!Job.Period) Job.Period = H.Interval(Data, R);
        Job.Left = Job.Period;
        const int Balance = R.Cost - Job.Paid;
        const int Due = Job.Step == 53 ? Balance : Balance / (53 - Job.Step);
        if (H.Cash < Due)
        {
            if (!Team && !Job.Short) Announce("資金不足");
            Job.Short = true;
            continue;
        }
        Job.Short = false;
        Job.Paid += Due;
        H.Cash -= Due;
        if (++Job.Step == 54)
        {
            Job.Paused = true;
            Job.Left = Job.Period = 0;
            if (!Team && R.Building) Announce("已就緒");
        }
    }
    // A power or facility change updates only the next period. Keep the
    // current countdown even if this tick has just started another interval.
    for (auto& Q : H.Queues)
        if (!Q.empty() && !Q.front().Paused)
            Q.front().Period = H.Interval(Data, Data.Rules[Q.front().Type]);
    for (auto& [Name, Charge] : H.Charge)
    {
        const auto& S = *Data.Special(Name);
        if (!H.Suspended.contains(Name) && Charge < S.Recharge) ++Charge;
    }
}
} // namespace Maho::Skirmish
