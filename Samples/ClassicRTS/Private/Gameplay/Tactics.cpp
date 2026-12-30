#include "Gameplay/Battle.h"
#include "Gameplay/Formation.h"
#include "Gameplay/Scoring.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <queue>
#include <random>

namespace Maho::Skirmish
{
namespace
{
int Tile(float P)
{
    return int(std::floor(P + .5f));
}
float Distance(const FActor& A, float X, float Y)
{
    return std::hypot(A.X - X, A.Y - Y);
}
int Direction(float DX, float DY)
{
    // Atlas direction 0 is north, 4 is east.
    return (Tile(std::atan2((DX + DY) * .5f, DX - DY) * (8.f / std::numbers::pi_v<float>)) + 20) % 16;
}

bool Occupied(const FCatalog& Data, const std::vector<unsigned char>& Blocked, const FCell* C)
{
    return C && Blocked[std::size_t(C - Data.Cells.data())] != 0;
}

// Keep the web project's tile iteration order. Ground movement cannot cross
// two touching foundations diagonally. Air movement does not use this graph.
template <class Visit>
void Neighbors(const FCatalog& Data, const std::vector<unsigned char>& Blocked, const FRule& R, const FCell& A,
               Visit&& Accept)
{
    for (int X = A.X - 1; X <= A.X + 1; ++X)
        for (int Y = A.Y - 1; Y <= A.Y + 1; ++Y)
        {
            const auto* B = Data.Cell(X, Y);
            if (B == &A || !Traversable(R, B) || Occupied(Data, Blocked, B)) continue;
            if (!R.Amphibious && std::abs(A.H - B->H) > 1) continue;
            if (X != A.X && Y != A.Y && Occupied(Data, Blocked, Data.Cell(A.X, Y)) &&
                Occupied(Data, Blocked, Data.Cell(X, A.Y)))
                continue;
            Accept(B);
        }
}

// orders.js route, using STL storage for the open set. Costs and the
// closest-reachable fallback are in map cells, independent of camera scale.
void Route(const FCatalog& Data, const std::vector<unsigned char>& Blocked, const FRule& R, const FCell* Start,
           const FCell* End, float Stop, std::deque<int>& Out)
{
    Out.clear();
    if (Start == End || R.Air)
    {
        Out.push_back(Key(End->X, End->Y));
        return;
    }

    struct FNode
    {
        const FCell* Cell;
        double Score;
        int Order;
        bool operator<(const FNode& B) const { return Score == B.Score ? Order > B.Order : Score > B.Score; }
    };
    const auto Index = [&](const FCell* C) { return std::size_t(C - Data.Cells.data()); };
    const auto Gap = [&](const FCell* C) { return std::hypot(C->X - End->X, C->Y - End->Y); };
    const auto N = Data.Cells.size();
    std::vector<const FCell*> Previous(N);
    std::vector<double> Cost(N, std::numeric_limits<double>::infinity());
    std::vector<unsigned char> Closed(N);
    std::priority_queue<FNode> Open;
    int Sequence = 0;
    Open.push({Start, 0, Sequence++});
    Cost[Index(Start)] = 0;
    auto* Best = Start;
    double Remaining = Gap(Start);
    while (!Open.empty())
    {
        auto* A = Open.top().Cell;
        Open.pop();
        const auto I = Index(A);
        if (Closed[I]) continue;
        Closed[I] = 1;
        const auto D = Gap(A);
        if (D < Remaining)
        {
            Remaining = D;
            Best = A;
        }
        if (D <= Stop)
        {
            Best = A;
            break;
        }
        Neighbors(Data, Blocked, R, *A, [&](const FCell* B) {
            const auto J = Index(B);
            const double G = Cost[I] + (A->X != B->X && A->Y != B->Y ? 1.4142 : 1) + (A->H == B->H ? 0 : .35);
            if (Closed[J] || G >= Cost[J]) return;
            Previous[J] = A;
            Cost[J] = G;
            Open.push({B, G + Gap(B) * 1.04, Sequence++});
        });
    }
    for (auto* B = Best; B != Start; B = Previous[Index(B)])
        Out.push_front(Key(B->X, B->Y));
}

// The nearest vein in the reachable region may not be the nearest in a
// straight line. Test the same height and occupancy rules used by movement.
const FCell* FindOre(const FCatalog& Data, const std::vector<unsigned char>& Blocked, const FRule& R,
                     const FCell* Start, const FView& World)
{
    if (!Start || World.Minerals.empty()) return nullptr;
    std::vector<unsigned char> Visited(Data.Cells.size());
    std::deque<const FCell*> Pending{Start};
    Visited[Start - Data.Cells.data()] = 1;
    while (!Pending.empty())
    {
        const auto* A = Pending.front();
        Pending.pop_front();
        if (World.Minerals.contains(Key(A->X, A->Y))) return A;
        Neighbors(Data, Blocked, R, *A, [&](const FCell* B) {
            auto& Used = Visited[B - Data.Cells.data()];
            if (!Used)
            {
                Used = 1;
                Pending.push_back(B);
            }
        });
    }
    return nullptr;
}

} // namespace

const FWeapon* FBattleFeature::WeaponFor(const FActor& A, const FActor* Victim, const FCell* Point)
{
    const auto& R = Type(A);
    if (R.Range <= 0 || R.Payload || (!Victim && !Point) || R.Primary == "DefuseKit" ||
        R.Primary == "MakeupKit" || R.Primary == "none") return nullptr;
    // A targeted cell has no armor or footprint. Its occupant is resolved on impact.
    static const FRule Ground{};
    const auto& Target = Victim ? Type(*Victim) : Ground;
    const bool Elite = Rank(A) > 1;
    std::string_view Primary = Elite && !R.ElitePrimary.empty() ? R.ElitePrimary : R.Primary;
    std::string_view Secondary = Elite && !R.EliteSecondary.empty() ? R.EliteSecondary : R.Secondary;
    if (R.CanBeOccupied)
    {
        if (A.Passengers.empty() || Target.Air) return nullptr;
        const bool SovietOccupant = Type(Get(A.Passengers[A.NextSoldier % A.Passengers.size()])).Id == "E2";
        Primary = SovietOccupant ? R.Secondary : R.Primary;
        Secondary = {};
    }
    else if (!R.Weapons.empty())
    {
        Primary = TurretWeapon(R, A, Elite);
        Secondary = {};
    }
    else if (R.Overpowerable)
    {
        Primary = A.Overpowered ? R.Secondary : R.Primary;
        Secondary = {};
    }
    else if (A.Stance)
        std::swap(Primary, Secondary);
    for (const auto* Id : {&Primary, &Secondary})
    {
        if (Id->empty() || *Id == "VirtualScanner" || *Id == "PrismSupport" || *Id == "AssaultBolt" ||
            *Id == "PsiWave" || *Id == "RadEruptionWeapon" || *Id == "ASWLauncher")
            continue;
        const auto* W = Data.Weapon(*Id);
        if (!W || W->Damage <= 0 || (Target.Air ? !W->AA : !W->AG) ||
            (Victim && W->Versus(Target.Armor) <= 0)) continue;
        if (Target.Wall && !W->Wall) continue;
        if ((W->MindControl || W->Parasite) && (!Victim || Target.Building || Target.Air)) continue;
        if (W->Parasite && (Victim->Shield > 0 || Victim->Parasite || !Target.Parasiteable)) continue;
        if (W->MindControl && Target.ImmuneToPsionics) continue;
        if ((*Id == "GoodTeeth" || *Id == "BadTeeth") && !Target.Foot) continue;
        if (Id->starts_with("SubTorpedo") && !Target.Boat)
        {
            const auto* Cell = Victim ? Data.Cell(Tile(Victim->X), Tile(Victim->Y)) : Point;
            if (!Cell || !Cell->Water) continue;
        }
        if (Id->starts_with("SquidGrab") && (!Target.Boat || Target.Organic)) continue;
        if (*Id == "DroneJump" && Target.Boat) continue;
        return W;
    }
    return nullptr;
}
bool FBattleFeature::Walk(int Id, int X, int Y, float Stop)
{
    auto& A = Get(Id);
    const auto& R = Type(A);
    const auto* Start = Data.Cell(Tile(A.X), Tile(A.Y));
    const auto* End = Data.Cell(X, Y);
    if (!Start || !End || !End->Inside || R.Building) return false;
    auto& P = Routes[Id];
    const int Goal = Key(X, Y);
    const auto Arrived = [&] { return Distance(A, float(X), float(Y)) <= Stop + .08f; };
    if (Arrived())
    {
        P.Waypoints.clear();
        return true;
    }
    if (P.Goal == Goal && P.Waypoints.empty() && P.Retry > World.Frame) return false;
    if (P.Goal != Goal || P.Waypoints.empty() ||
        (!R.Air && Occupied(Data, Blocked, Data.Cell(P.Waypoints.front() % 512, P.Waypoints.front() / 512))))
    {
        P.Goal = Goal;
        P.Retry = 0;
        Route(Data, Blocked, R, Start, End, Stop, P.Waypoints);
        // Rounding to a cell can place us inside the stop radius before
        // the center of the actor has arrived. Finish that last fraction.
        if (P.Waypoints.empty() && std::hypot(Start->X - X, Start->Y - Y) <= Stop)
            P.Waypoints.push_back(Key(Start->X, Start->Y));
        if (P.Waypoints.empty())
        {
            P.Retry = World.Frame + 120;
            return false;
        }
    }
    const int Next = P.Waypoints.front();
    const float DX = float(Next % 512) - A.X, DY = float(Next / 512) - A.Y;
    const float D = std::hypot(DX, DY);
    if (D > .001f)
    {
        A.Moving = true;
        A.Direction = Direction(DX, DY);
        A.Gun = -1;
    }
    const float Speed = R.Speed * A.SpeedBonus * (Trait(A, "FASTER") ? Data.VeteranSpeed : 1.f);
    if (D <= Speed)
    {
        A.X = float(Next % 512);
        A.Y = float(Next / 512);
        P.Waypoints.pop_front();
    }
    else
    {
        A.X += DX * (Speed / D);
        A.Y += DY * (Speed / D);
    }
    if (R.Crusher && !R.Air && !R.Boat)
        for (const auto& B : World.Actors)
            if (B.Team != A.Team && B.Team >= 0 && Type(B).Foot && Type(B).Crushable && !Type(B).Air &&
                Tile(A.X) == Tile(B.X) && Tile(A.Y) == Tile(B.Y) && Distance(A, B.X, B.Y) <= .52f)
            {
                auto& Victim = Get(B.Serial);
                if (Victim.HP > 0 && !Victim.Shield && !Victim.Riding)
                {
                    Victim.HP = 0;
                    CombatLoss(Victim.Serial, A.Team, Id);
                }
            }
    if (!Arrived()) return false;
    P.Waypoints.clear();
    return true;
}

void FBattleFeature::Collect(int Id)
{
    auto& O = Orders(Id);
    if (O.Wait > 0)
    {
        --O.Wait;
        return;
    }
    auto& A = Get(Id);
    const auto& R = Type(A);
    auto& H = World.Houses[A.Team];
    const auto* Ore = Data.Cell(O.X, O.Y);
    if (A.Cargo < R.Storage && !A.Unloading)
    {
        if (!Ore || !World.Minerals.contains(Key(O.X, O.Y)))
            Ore = FindOre(Data, Blocked, R, Data.Cell(Tile(A.X), Tile(A.Y)), World);
        if (Ore)
        {
            O.X = Ore->X;
            O.Y = Ore->Y;
            if (!Walk(Id, O.X, O.Y, .35f))
            {
                if (Routes[Id].Retry > World.Frame)
                {
                    O.X = O.Y = 0;
                    O.Wait = 60;
                }
                return;
            }
            auto It = World.Minerals.find(Key(O.X, O.Y));
            if (It != World.Minerals.end())
            {
                ++A.Cargo;
                A.CargoValue += Ore->Gem && !World.SpentGems.contains(It->first) ? Data.GemValue : Data.OreValue;
                if (--It->second == 0)
                {
                    if (Ore->Gem) World.SpentGems.insert(It->first);
                    World.Minerals.erase(It);
                }
                O.Wait = Data.HarvestWait;
            }
            return;
        }
        if (!A.Cargo)
        {
            O.Wait = 90;
            return;
        }
    }
    const auto& Refineries = Data.Groups.at("PROC");
    const FActor* Closest = nullptr;
    float Best = std::numeric_limits<float>::infinity();
    for (const auto& B : World.Actors)
    {
        if (B.Team != A.Team || B.Build || B.HP <= 0 || !Type(B).Building ||
            std::find(Refineries.begin(), Refineries.end(), Type(B).Id) == Refineries.end())
            continue;
        const auto D = Distance(A, B.X, B.Y);
        if (D < Best)
        {
            Best = D;
            Closest = &B;
        }
    }
    if (!Closest)
    {
        O.Wait = 60;
        return;
    }
    const int X = Tile(Closest->X), Y = Tile(Closest->Y);
    if (R.Teleporter && Best > 4)
    {
        const FCell* Spot = nullptr;
        for (int U = X - 4; U <= X + 4; ++U)
            for (int V = Y - 4; V <= Y + 4; ++V)
            {
                const auto* C = Data.Cell(U, V);
                if (!Traversable(R, C) || Occupied(Data, Blocked, C)) continue;
                const float D = std::hypot(float(U - X), float(V - Y));
                if (D < Best)
                {
                    Spot = C;
                    Best = D;
                }
            }
        if (Spot)
        {
            A.X = float(Spot->X);
            A.Y = float(Spot->Y);
            Routes[Id].Waypoints.clear();
        }
    }
    if (!Walk(Id, X, Y, 2.8f)) return;
    const int Credits = DepositOre(Data, H, A, A.Team, Options.Level);
    if (!A.Team && Credits)
        World.Effects.push_back({A.X, A.Y, 0, "income", "borerefa", 0, 0, 65, Id, Closest->Serial, Credits});
    A.Unloading = A.Cargo > 0;
    O.X = O.Y = 0;
    // Collect decrements the wait on a separate visit. A mixed load
    // resumes service after one dump period, without returning to the field.
    O.Wait = A.Unloading ? std::max(0, Data.UnloadWait - 2) : Data.UnloadWait;
}

void FBattleFeature::Combat(int Id)
{
    auto& A = Get(Id);
    auto& O = Orders(Id);
    const auto& R = Type(A);
    if (A.Stance && R.Secondary == "RadEruptionWeapon")
    {
        if (!A.Cooldown)
            if (const auto* W = Data.Weapon(R.Secondary))
            {
                Irradiate(A.X, A.Y, W->Range, A.Team, W->RadLevel);
                A.Cooldown = W->Reload;
            }
        return;
    }
    auto& P = Routes[Id];
    const int Charge = R.Overpowerable ? TeslaCharge(Id) : 0;
    A.Overpowered = Charge > 0;
    if (R.Powered && !World.Houses[A.Team].Powered() && Charge < Data.TeslaPowerMin)
    {
        if (A.Prism.Active)
        {
            A.Prism = {};
            O = {};
            P.Focus = 0;
        }
        return;
    }
    if (R.AirportBound && R.Ammo > 0)
    {
        if (A.Ammo < 0) A.Ammo = R.Ammo;
        if (!A.Ammo || O.Wait > 0)
        {
            const FActor* Base = nullptr;
            for (const auto& B : World.Actors)
                if (B.Team == A.Team && B.HP > 0 && !B.Build && Type(B).Helipad &&
                    (!Base || Distance(A, B.X, B.Y) < Distance(A, Base->X, Base->Y)))
                    Base = &B;
            if (!Base || !Walk(Id, Tile(Base->X), Tile(Base->Y), .08f)) return;
            if (++O.Wait >= Data.PlaneReload)
            {
                ++A.Ammo;
                O.Wait = A.Ammo >= R.Ammo ? 0 : 1;
            }
            return;
        }
    }
    const auto Target = [&](int Serial) -> FActor* {
        if (Serial <= 0 || !Live.contains(Serial)) return nullptr;
        auto& B = Get(Serial);
        if (!O.Force && !World.Detected(Data, B, A.Team)) return nullptr;
        return B.HP > 0 && !B.Riding && (B.Team >= 0 || Serial == O.Target) &&
                       (B.Team != A.Team || (Serial == O.Target && (O.Force || CanReleaseByWave(Data, A, B))))
                   ? &B : nullptr;
    };
    const float GuardRadius = std::max(float(std::max(R.Sight, R.GuardRange)), R.Range);
    const auto BeyondGuard = [&](const FActor& B) {
        return O.Guard && Distance(B, float(O.X), float(O.Y)) > GuardRadius + 2.f + Type(B).Radius;
    };
    auto* Victim = Target(O.Target);
    if (O.Target && !Victim)
    {
        O = {};
        P = {};
    }
    const auto* Point = O.Force && !O.Target ? Data.Cell(O.X, O.Y) : nullptr;
    int PrismFactor = 0;
    if (A.Prism.Active)
    {
        if (!Victim && !Point) Victim = Target(P.Focus);
        PrismFactor = VisitPrism(A, Victim, Point);
        if (!PrismFactor) return;
    }
    else if (!Victim && !Point && (!O.Moving || O.Assault || R.OpportunityFire) && R.Range > 0 && !R.AirportBound)
    {
        Victim = Target(P.Focus);
        if (Victim && (BeyondGuard(*Victim) || Distance(A, Victim->X, Victim->Y) > std::max(13.f, R.Range)))
            Victim = nullptr;
        if ((World.Frame + Id) % (O.Guard ? 36 : O.Moving && R.OpportunityFire ? 6 : 12) == 0)
        {
            float Best = std::numeric_limits<float>::infinity();
            Victim = nullptr;
            for (const auto& B : World.Actors)
            {
                if (B.Team == A.Team || B.Team < 0 || B.HP <= 0 || Type(B).Wall) continue;
                const auto D = Distance(A, B.X, B.Y), Edge = D - Type(B).Radius;
                if (Edge >= Best || BeyondGuard(B)) continue;
                const auto* W = WeaponFor(A, &B);
                if (!W || Edge > std::max(W->Range, O.Assault ? 8.f : O.Guard ? GuardRadius : 0.f) || (W->Spawner && D < W->MinimumRange))
                    continue;
                if (A.Team ? World.Obscured(Data, B, A.Team) : !World.VisibleTerrain(Data, B)) continue;
                if (auto* Candidate = Target(B.Serial))
                {
                    Best = Edge;
                    Victim = Candidate;
                }
            }
            P.Focus = Victim ? Victim->Serial : 0;
        }
    }
    if (Victim || Point)
    {
        const auto* W = WeaponFor(A, Victim, Point);
        const float X = Victim ? Victim->X : float(Point->X), Y = Victim ? Victim->Y : float(Point->Y);
        const int TargetId = Victim ? Victim->Serial : 0;
        const float D = Distance(A, X, Y);
        if (!W || (W->Spawner && D < W->MinimumRange))
        {
            if (O.Target || O.Force) O = {};
            P.Focus = 0;
        }
        else
        {
            const float Reach = W->Range + (Victim ? Type(*Victim).Radius : 0.f);
            if (D <= Reach)
            {
                if (!A.Cooldown)
                {
                    if (W->Id == "PrismShot" && !PrismFactor)
                    {
                        PollPrism(A, TargetId, X, Y);
                        return;
                    }
                    (R.Turret ? A.Gun : A.Direction) = Direction(X - A.X, Y - A.Y);
                    A.Cooldown = W->Reload;
                    if (R.Cloakable && W->RevealsCloak)
                        A.ExposedUntil = World.Frame + Data.CloakingStages * 3;
                    A.FiringUntil = World.Frame + 10;
                    if (W->Parasite && Victim)
                    {
                        AttachParasite(Id, TargetId, *W);
                        return;
                    }
                    if (!W->Beam) World.Effects.push_back({A.X, A.Y, 0, "muzzle", W->Report});
                    if (R.AirportBound && A.Ammo > 0) --A.Ammo;
                    if (W->MindControl && Victim)
                    {
                        Victim->Team = A.Team;
                        Orders(Victim->Serial) = {};
                        Routes[Victim->Serial] = {};
                        O = {};
                        P = {};
                        return;
                    }
                    const FWeapon* Hit = W;
                    int Damage = W->Damage, Count = W->Burst;
                    // combat.js commits one ordinary projectile per visit.
                    // Only an actor still alive with a valid target may fire
                    // the rest of its burst. Aircraft and payloads fire salvos.
                    if (R.Kind != 'A' && !W->Spawner && !W->Suicide && !W->AreaFire && !W->Parasite &&
                        W->Warhead != "ChronoBeam")
                    {
                        Count = 1;
                        const int Aim = TargetId ? TargetId : Key(Tile(X), Tile(Y));
                        if (A.BurstTarget != Aim || A.BurstWeapon != W->Ordinal) A.BurstStep = 0;
                        if (A.BurstStep + 1 < W->Burst)
                        {
                            int Delay = R.Kind == 'V' && A.BurstStep < int(R.BurstDelays.size())
                                ? R.BurstDelays[A.BurstStep] : -1;
                            A.Cooldown = Delay < 0 ? 3 + Draw(3) : Delay;
                        }
                        else
                        {
                            A.Cooldown += Draw(3);
                            if (Trait(A, "ROF")) A.Cooldown = int(A.Cooldown * double(Data.VeteranROF));
                            if (R.CanBeOccupied && !A.Passengers.empty()) A.Cooldown /= A.Passengers.size();
                        }
                        if (W->Burst > 1)
                        {
                            A.BurstStep = (A.BurstStep + 1) % W->Burst;
                            A.BurstTarget = Aim;
                            A.BurstWeapon = W->Ordinal;
                        }
                        if (R.CanBeOccupied && !A.Passengers.empty())
                            A.NextSoldier = (A.NextSoldier + 1) % A.Passengers.size();
                        A.Cooldown = std::max(1, A.Cooldown);
                    }
                    if (W->Sonic)
                    {
                        FImpact Pulse{World.Frame + 1, A.Team, Id, TargetId, X, Y, W, W->AmbientDamage, -1,
                                      Point != nullptr};
                        Pulse.Wave = {World.Frame, Id, TargetId, W->Ordinal, double(.05f), 0, A.X, A.Y, X, Y};
                        if (World.Visible(Data, A))
                            World.Effects.push_back({A.X, A.Y, 0, "report", W->Report, 0, 0, 4, Id});
                        Impacts.push_back(Pulse);
                        return;
                    }
                    int Travel =
                        W->Beam || W->Speed <= 0 ? 1 : std::clamp(int(std::round(D * 90.f / W->Speed)), 2, 100);
                    int Stagger = 4;
                    if (W->Spawner)
                    {
                        const auto* Payload = Data.Find(R.Spawns);
                        if (!Payload) return;
                        Count = std::max(1, R.SpawnCount);
                        Travel = int(std::ceil(D / Payload->Speed));
                        if (R.PayloadDamage > 0)
                        {
                            Hit = &Data.Warheads.at(R.PayloadWarhead);
                            Damage = R.PayloadDamage;
                            Stagger = 9;
                            A.Cooldown = std::max(A.Cooldown, R.SpawnRegen);
                        }
                        else
                        {
                            Hit = Data.Weapon(Payload->Primary);
                            if (!Hit) return;
                            Damage = Hit->Damage;
                            Stagger = 6;
                            A.Cooldown = std::max(A.Cooldown, Travel * 2 + R.SpawnReload);
                            Travel += 10;
                        }
                    }
                    if (W->Suicide)
                    {
                        A.HP = 0;
                        CombatLoss(Id, A.Team, Id);
                    }
                    Damage = int(double(Damage) * A.PowerBonus);
                    if (Trait(A, "FIREPOWER")) Damage = int(double(Damage) * Data.VeteranCombat);
                    if (PrismFactor) Damage = int(std::int64_t(Damage) * PrismFactor / 256);
                    for (int I = 0; I < Count; ++I)
                    {
                        const bool Audible = W->Beam && I == 0 && World.Visible(Data, A);
                        World.Effects.push_back({A.X, A.Y, -I * Stagger, W->Beam ? "beam" : "shot",
                                                 Audible ? (W->Report.empty() ? "vpriatta" : W->Report) : "",
                                                 X, Y, W->Beam ? (W->LaserDuration ? W->LaserDuration : 9) : Travel,
                                                 Id, TargetId});
                        Impacts.push_back({World.Frame + Travel + I * Stagger, A.Team, Id, TargetId,
                                           X, Y, Hit, Damage, -1, Point != nullptr});
                    }
                }
                if (!O.Moving || O.Assault || O.Target || A.HP <= 0) return;
            }
            else if (!R.Building && !A.Stance && (O.Target || O.Assault || O.Guard || O.Force))
            {
                Walk(Id, Tile(X), Tile(Y), std::max(0.f, Reach - .08f));
                return;
            }
            else if (A.Stance || R.Building) return;
        }
    }
    if (O.Guard && !Victim && Distance(A, float(O.X), float(O.Y)) > .5f)
        Walk(Id, O.X, O.Y, .5f);
    if (!R.Building && O.Moving && (Walk(Id, O.X, O.Y, 0) || P.Retry > World.Frame))
    {
        if (A.PlantRally)
        {
            FinishPlantRally(Id);
            return;
        }
        O.Moving = false;
        O.Assault = false;
    }
}

void FBattleFeature::ApplyDamage(int Id, int Team, int Source, const FWeapon& Weapon, double Amount, int Distance256)
{
    auto& B = Get(Id);
    const auto& T = Type(B);
    if (B.HP <= 0 || B.Riding || Amount <= 0) return;
    // Sonic release precedes the ordinary protection and armor checks.
    if (Weapon.Sonic && B.Parasite)
    {
        DetachParasite(Id);
        if (Live.contains(Source))
        {
            if (Orders(Source).Target == Id)
            {
                Orders(Source) = {};
                Routes.erase(Source);
                NextOrder(Source);
            }
            else if (auto It = Routes.find(Source); It != Routes.end() && It->second.Focus == Id)
                It->second.Focus = 0;
        }
    }
    if (B.Shield > 0 || (T.Wall && !Weapon.Wall)) return;
    if (T.ImmuneToRadiation && std::find(Data.RadiationWarheads.begin(), Data.RadiationWarheads.end(),
                                         Weapon.Warhead) != Data.RadiationWarheads.end())
        return;
    // Each stage truncates independently before spread and armor-type scaling.
    int Adjusted = int(std::trunc(Amount) / B.ArmorBonus);
    if (Trait(B, "STRONGER")) Adjusted = int(double(Adjusted) / Data.VeteranArmor);
    const int Loss = Weapon.WarheadDamage(std::max(1, Adjusted), T.Armor, Distance256, Data.MaxDamage);
    if (Loss <= 0) return;
    const int VictimTeam = B.Team;
    B.HP = std::max(0, B.HP - Loss);
    if (T.Building && !T.Wall && VictimTeam >= 0 && Team >= 0 && Team != VictimTeam)
        World.Houses[VictimTeam].LastBaseHit = World.Frame;
    B.FlashUntil = World.Frame + 5;
    if (T.CanBeOccupied && !B.Passengers.empty() && B.HP > 0 && B.HP * 2 <= T.Strength) Unload(Id);
    if (!VictimTeam && Team > 0 && !T.Payload)
        World.Effects.push_back({B.X, B.Y, 0, "alarm", "", 0, 0, 1});
    if (!B.HP) CombatLoss(Id, Team, Source);
}

void FBattleFeature::Irradiate(float X, float Y, float Radius, int Team, int Level)
{
    if (Level <= 0 || Radius <= 0) return;
    Level = std::min(Level, Data.RadMax);
    const int End = World.Frame + int(std::ceil(Level * Data.RadDuration));
    const FRadField Fresh{X, Y, Radius, Team, Level, World.Frame, End};
    for (auto& Field : World.Radiation)
        if (X == Field.X && Y == Field.Y && Team == Field.Team)
        {
            Field = Fresh;
            return;
        }
    World.Radiation.push_back(Fresh);
}

void FBattleFeature::TickRadiation()
{
    if (World.Radiation.empty()) return;
    std::erase_if(World.Radiation, [&](const auto& Field) { return Field.End <= World.Frame; });
    if (World.Frame % Data.RadDelay) return;
    const auto& Warhead = Data.Warheads.at(Data.RadSite);
    for (const auto& Field : World.Radiation)
    {
        const double Strength = double(Field.Level) * (Field.End - World.Frame) / (Field.End - Field.Born);
        for (const auto& [Id, Entity] : Live)
        {
            const auto& A = Get(Id);
            const auto& R = Type(A);
            if (A.HP <= 0 || A.Riding || R.Air || R.Building || R.ImmuneToRadiation) continue;
            const double D = Distance(A, Field.X, Field.Y);
            if (D < Field.Radius)
                ApplyDamage(Id, -1, 0, Warhead, Strength * (1 - D / Field.Radius) * Data.RadFactor);
        }
    }
}

int FBattleFeature::GroundVictim(int X, int Y)
{
    // A building covers its entire foundation. Otherwise, the oldest live
    // ground unit at the point gets the direct hit, even if it is the shooter.
    int First = 0;
    for (const auto& [Id, Entity] : Live)
    {
        const auto& B = Get(Id);
        const auto& R = Type(B);
        if (B.HP <= 0 || B.Riding || R.Air) continue;
        if (R.Building)
        {
            const int I = X - Tile(B.X) + (R.Width - 1) / 2;
            const int J = Y - Tile(B.Y) + (R.Height - 1) / 2;
            if (I >= 0 && I < R.Width && J >= 0 && J < R.Height) return Id;
        }
        else if (!First && Tile(B.X) == X && Tile(B.Y) == Y) First = Id;
    }
    return First;
}

void FBattleFeature::ResolveImpacts()
{
    // This phase is the only one that may spawn airborne reinforcements.
    // Never retain an entity row or a snapshot iterator across Spawn.
    if (Impacts.empty()) return;
    // Resolve only the shots present on entry. Retained shots and child
    // beams share one ordered list for the following visit.
    Resolving.swap(Impacts);
    for (const auto& Shot : Resolving)
    {
        if (Shot.Due > World.Frame)
        {
            Impacts.push_back(Shot);
            continue;
        }
        if (Shot.Wave.Start)
        {
            AdvanceWave(Shot);
            continue;
        }
        if (Shot.DropType >= 0)
        {
            const FCell* Spot = nullptr;
            float Best = std::numeric_limits<float>::infinity();
            for (int X = Tile(Shot.X) - 3; X <= Tile(Shot.X) + 3; ++X)
                for (int Y = Tile(Shot.Y) - 3; Y <= Tile(Shot.Y) + 3; ++Y)
                {
                    const auto* C = Data.Cell(X, Y);
                    if (!Traversable(Data.Rules[Shot.DropType], C) || Occupied(Data, Blocked, C)) continue;
                    float D = std::hypot(X - Shot.X, Y - Shot.Y);
                    for (const auto& B : World.Actors)
                        if (B.HP > 0 && Tile(B.X) == X && Tile(B.Y) == Y)
                        {
                            D += 8;
                            break;
                        }
                    if (D < Best)
                    {
                        Best = D;
                        Spot = C;
                    }
                }
            if (Spot) Spawn(Shot.Team, Shot.DropType, Spot->X, Spot->Y);
            continue;
        }
        const auto& W = *Shot.Weapon;
        float X = Shot.X, Y = Shot.Y;
        if (Shot.Target)
        {
            if (!Live.contains(Shot.Target)) continue;
            const auto& Aim = Get(Shot.Target);
            if (Aim.HP <= 0 || Aim.Riding) continue;
            X = Aim.X;
            Y = Aim.Y;
        }
        const int Primary = Shot.GroundPoint ? GroundVictim(Tile(X), Tile(Y)) : Shot.Target;
        for (const auto& [Id, Entity] : Live)
        {
            if (Id == Shot.Source && Id != Primary) continue;
            if (Id != Primary && !W.Spread) continue;
            auto& B = Get(Id);
            const auto& T = Type(B);
            if (B.HP <= 0 || B.Riding || B.Shield > 0 || (T.Wall && !W.Wall)) continue;
            const float D = Id == Primary ? 0.f : std::max(0.f, Distance(B, X, Y) - T.Radius);
            if (Id != Primary && (D > W.Spread || T.Air)) continue;
            ApplyDamage(Id, Shot.Team, Shot.Source, W, Shot.Damage, int(D * 256));
        }
        if (W.ShrapnelCount) SplitBeam(Shot, X, Y);
        if (W.RadLevel > 0) Irradiate(X, Y, W.Spread, Shot.Team, W.RadLevel);
        const bool Foot = Live.contains(Shot.Source) && Type(Get(Shot.Source)).Foot;
        if (!Shot.Source && Shot.Weapon == Data.Weapon("NukePayload"))
            World.Effects.push_back({X, Y, 0, "nukeanim", "gexp05a", 0, 0, 116});
        else if (!Shot.Source)
            World.Effects.push_back({X, Y, 0, "wclbolt" + std::to_string(1 + World.Frame % 3), "gexp05a", 0, 0, 14});
        else
            World.Effects.push_back({X, Y, 0, Foot ? "hit" : W.Warhead == "V3WH" ? "explolrg" : "blast",
                                     "", 0, 0, Foot ? 9 : 15});
    }
    Resolving.clear();
}

void FBattleFeature::StepActors()
{
    MarkFoundations(Data, World, Blocked);
    TickRadiation();
    ResolveImpacts();
    // A box selection delivers one order per actor. Assign separate goals
    // only on issue, as in orders.js groupOrder. Moving units may cross.
    std::map<std::pair<int, int>, std::vector<int>> Groups;
    for (const auto& [Id, Entity] : Live)
    {
        const auto& O = Orders(Id);
        if (!O.Moving || O.Target || O.Force || Routes.contains(Id)) continue;
        const auto& A = Get(Id);
        if (A.HP <= 0 || A.Team < 0 || Type(A).Building || Type(A).Miner || A.Egress.Plant || A.PlantRally) continue;
        Groups[{A.Team, Key(O.X, O.Y)}].push_back(Id);
    }
    for (const auto& [Group, Members] : Groups)
    {
        const int X = Group.second % 512, Y = Group.second / 512;
        FFormation Cells(Data, Blocked, X, Y, Members.size());
        for (int Id : Members)
        {
            auto& O = Orders(Id);
            Cells.Assign(Type(Get(Id)), O.X, O.Y);
        }
    }
    for (const auto& [Id, Entity] : Live)
    {
        auto& A = Get(Id);
        // The door poll consumes the shared random stream in actor order.
        if (A.Bay.Vehicle && A.Team >= 0 && A.HP > 0 && !A.Riding) PollBay(Id);
        if (Type(A).DisguiseWhenStill)
        {
            if (A.Moving) A.StillSince = -1;
            else if (A.StillSince < 0) A.StillSince = World.Frame;
        }
        if (A.Egress.Plant && A.Team >= 0 && A.HP > 0 && !A.Riding && !A.Build && !A.Selling &&
            LeavePlant(Id)) continue;
        A.Moving = false;
        // The final construction step consumes this visit. Iron Curtain
        // duration still elapses, but the retained weapon clock is paused.
        if (A.Team >= 0 && A.HP > 0 && Type(A).TickTank &&
            (A.Build > 0 || World.Frame < A.DeployAt + Type(A).BuildUp))
        {
            if (A.Shield > 0) --A.Shield;
            continue;
        }
        if (A.Team < 0 || A.HP <= 0 || A.Build > 0 || A.Selling || A.Riding) continue;
        if (A.Clearance >= 0 && ClearTraffic(Id)) continue;
        if (A.Parasite && VisitParasite(Id))
        {
            if (A.Shield > 0) --A.Shield;
            continue;
        }
        if (A.HP < Type(A).Strength && Data.RepairInterval > 0 && World.Frame % Data.RepairInterval == 0 &&
            (Type(A).SelfHealing || Trait(A, "SELF_HEAL"))) ++A.HP;
        if (A.Cooldown > 0) --A.Cooldown;
        if (A.Shield > 0) --A.Shield;
        const auto& R = Type(A);
        if (R.Building && R.Range <= 0) continue;
        // Resolve impacts before advancing a queue. A target destroyed by this
        // frame's salvo releases the next command without an extra idle tick.
        auto& O = Orders(Id);
        if (O.Target && (!Live.contains(O.Target) || Get(O.Target).HP <= 0 || Get(O.Target).Riding ||
            (!O.Force && !O.Capture && !O.Interact && !O.Escort &&
             ((Get(O.Target).Team == A.Team && !CanReleaseByWave(Data, A, Get(O.Target))) ||
              !World.Detected(Data, Get(O.Target), A.Team)))))
        {
            O = {};
            Routes.erase(Id);
        }
        if (!O.Moving && !O.Target && !O.Force && !O.Guard && !Waypoints.empty()) NextOrder(Id);
        if (Orders(Id).Capture)
            Capture(Id);
        else if (Orders(Id).Infiltrate)
            Infiltrate(Id);
        else if (Orders(Id).Interact || Orders(Id).Escort)
            Interact(Id);
        else
            Combat(Id);
        if (A.HP > 0 && R.Miner && !O.Moving && !O.Target && !O.Force) Collect(Id);
    }
    if (World.Frame % 16 == 0) SettleTraffic();
}

void FBattleFeature::Strike(const FCommand& C)
{
    if (C.Team < 0 || C.Team >= int(World.Houses.size())) return;
    auto& H = World.Houses[C.Team];
    const auto* Rule = Data.Special(C.Special);
    const auto* Center = Data.Cell(C.X, C.Y);
    auto Charge = H.Charge.find(C.Special);
    if (!Rule || !Center || !Center->Inside || Charge == H.Charge.end() || Charge->second < Rule->Recharge ||
        H.Suspended.contains(C.Special) || (Rule->Disableable && !Options.Super))
        return;
    const float X = float(C.X), Y = float(C.Y);
    if (C.Special == "MultiSpecial")
    {
        const auto* Payload = Data.Weapon("NukePayload");
        if (!Payload) return;
        World.Effects.push_back({X, Y, 38 - Rule->Delay, "nukefall", "", 0, 0, 38, C.Team});
        Impacts.push_back({World.Frame + Rule->Delay, C.Team, 0, 0, X, Y, Payload, Rule->Damage});
    }
    else if (C.Special == "LightningStormSpecial")
    {
        const auto* Bolt = &Data.Warheads.at(Rule->Warhead);
        if (std::any_of(Impacts.begin(), Impacts.end(), [&](const auto& I) { return I.Weapon == Bolt; })) return;
        const int Start = World.Frame + Rule->Delay;
        const int Radius = Rule->CellSpread / 2;
        // Deterministic local scatter. Timing follows the web project's
        // global frame counter. The site's full RNG stream is not imported.
        std::minstd_rand Spread(static_cast<unsigned>(Start));
        const auto Offset = [&] { return int(Spread() % unsigned(Radius * 2 + 1)) - Radius; };
        const auto BoltAt = [&](int Frame, float U, float V) {
            World.Effects.push_back({U, V, World.Frame - Frame, "wccloud" + std::to_string(1 + Frame % 3), "", 0, 0, 59});
            Impacts.push_back({Frame + 30, C.Team, 0, 0, U, V, Bolt, Rule->Damage});
        };
        for (int Frame = Start + 1; Frame <= Start + Rule->Duration; ++Frame)
        {
            if (Rule->HitDelay > 0 && Frame % Rule->HitDelay == 0)
                BoltAt(Frame, X, Y);
            if (Rule->ScatterDelay <= 0 || Frame % Rule->ScatterDelay) continue;
            for (int Attempt = 0; Attempt < 3; ++Attempt)
            {
                const int U = C.X + Offset(), V = C.Y + Offset();
                const auto* Spot = Data.Cell(U, V);
                if (!Spot || !Spot->Inside) continue;
                const bool Near = std::any_of(Impacts.begin(), Impacts.end(), [&](const auto& I) {
                    return I.Weapon == Bolt && I.Due + 30 >= Frame &&
                           std::abs(U - I.X) + std::abs(V - I.Y) < Data.LightningSeparation;
                });
                if (Near) continue;
                BoltAt(Frame, float(U), float(V));
                break;
            }
        }
    }
    else if (C.Special == "IronCurtainSpecial")
    {
        World.Effects.push_back({X, Y, 0, "ironblst", "", 0, 0, 52});
        for (const auto& [Id, Entity] : Live)
        {
            auto& A = Get(Id);
            const auto& R = Type(A);
            const int Left = Tile(A.X) - (R.Width - 1) / 2, Top = Tile(A.Y) - (R.Height - 1) / 2;
            if (A.HP <= 0 || A.Riding || R.Air || Left > C.X + 1 || Top > C.Y + 1 || Left + R.Width <= C.X - 1 ||
                Top + R.Height <= C.Y - 1)
                continue;
            if (R.Foot)
            {
                if (!A.Shield)
                {
                    A.HP = 0;
                    CombatLoss(Id, C.Team, 0);
                }
            }
            else
                A.Shield = Rule->Duration;
        }
    }
    else if (C.Special == "ChronoSphereSpecial")
    {
        const int From = C.Target;
        const auto* Origin = Data.Cell(From % 512, From / 512);
        if (From <= 0 || !Origin || !Origin->Inside) return;
        World.Effects.push_back({float(Origin->X), float(Origin->Y), 0, "chronofd", "", 0, 0, 30});
        World.Effects.push_back({X, Y, 0, "chronofd", "", 0, 0, 30});
        std::set<int> Taken;
        std::vector<int> Group;
        for (const auto& A : World.Actors)
        {
            const auto& R = Type(A);
            if (A.HP <= 0 || R.Air) continue;
            const int U = Tile(A.X), V = Tile(A.Y);
            if (!R.Building && std::abs(U - From % 512) <= 1 && std::abs(V - From / 512) <= 1)
                Group.push_back(A.Serial);
            else
                for (int I = 0; I < R.Width; ++I)
                    for (int J = 0; J < R.Height; ++J)
                        Taken.insert(Key(U - (R.Width - 1) / 2 + I, V - (R.Height - 1) / 2 + J));
        }
        for (int Id : Group)
        {
            auto& A = Get(Id);
            const auto& R = Type(A);
            const int U = C.X + Tile(A.X) - From % 512, V = C.Y + Tile(A.Y) - From / 512;
            if (R.Foot || !Traversable(R, Data.Cell(U, V)) || Taken.contains(Key(U, V)))
            {
                if (!A.Shield && A.HP > 0)
                {
                    A.HP = 0;
                    CombatLoss(Id, C.Team, 0);
                }
                continue;
            }
            A.X = float(U);
            A.Y = float(V);
            Orders(Id) = {};
            Routes.erase(Id);
            Taken.insert(Key(U, V));
        }
    }
    else if (C.Special == "ParaDropSpecial" || C.Special == "AmericanParaDropSpecial")
    {
        const int Group = C.Special == "AmericanParaDropSpecial" ? 2 : FactionIndex(H.Country) == 1 ? 1 : 0;
        const int TypeIndex = Index(Data.DropUnit[Group]);
        if (TypeIndex < 0) return;
        for (int I = 0; I < Data.DropCount[Group]; ++I)
            Impacts.push_back({World.Frame + 3 + I * 5, C.Team, 0, 0, X, Y, nullptr, 0, TypeIndex});
    }
    else
        return;
    Charge->second = 0;
    for (const auto& [Id, Entity] : Live)
    {
        auto& A = Get(Id);
        if (A.Team == C.Team && A.HP > 0 && !A.Build && Type(A).SuperWeapon == C.Special)
            A.LastUsed = World.Frame;
    }
    if (!C.Team) Announce(Rule->Name);
}
} // namespace Maho::Skirmish
