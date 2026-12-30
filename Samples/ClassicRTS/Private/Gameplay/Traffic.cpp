#include "Gameplay/Battle.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <vector>

namespace Maho::Skirmish
{
namespace
{
bool Foundation(const FCatalog& Data, const std::vector<unsigned char>& Blocked, const FCell* Cell)
{
    return Cell && Blocked[Cell - Data.Cells.data()] != 0;
}

bool CanSettle(const FCatalog& Data, const std::vector<unsigned char>& Blocked, const FRule& Unit, const FCell* Cell)
{
    return Traversable(Unit, Cell) && !Foundation(Data, Blocked, Cell);
}

// Only the temporary route is discarded. The order, focus and any queued
// follow-up commands are independent of this short sidestep.
void ResetRoute(FPath& Route)
{
    Route.Goal = -1;
    Route.Retry = 0;
    Route.Waypoints.clear();
}
} // namespace

bool FBattleFeature::ClearTraffic(int Id)
{
    auto& A = Get(Id);
    if (A.Clearance < 0) return false;
    auto& Route = Routes[Id];
    const auto* Goal = Data.Cell(A.Clearance % 512, A.Clearance / 512);
    if (World.Frame <= A.ClearUntil && World.Frame >= Route.Retry && CanSettle(Data, Blocked, Type(A), Goal))
    {
        // Walk reports arrival after the last movement step. In orders.js
        // clearance ends when entering a tick already inside the tolerance.
        const bool AtGoal = std::hypot(A.X - Goal->X, A.Y - Goal->Y) <= .08f;
        if (!Walk(Id, Goal->X, Goal->Y, 0) || !AtGoal) return true;
    }
    ResetRoute(Route);
    A.Clearance = -1;
    A.ClearUntil = 0;
    A.Moving = false;
    return false;
}

void FBattleFeature::SettleTraffic()
{
    if (World.Frame % 16 != 0) return;

    std::map<int, std::vector<int>> Busy;
    std::set<int> Reserved;
    std::vector<int> Displaced;
    const auto Fixed = [&](int Id) {
        const auto& A = Get(Id);
        const auto& Order = Orders(Id);
        const bool BoardingOrMending = Order.Interact &&
            (!Live.contains(Order.Target) || !Type(Get(Order.Target)).CanBeOccupied);
        return A.Parasite || A.Stance || Type(A).Miner || A.Clearance >= 0 || Order.Escort || BoardingOrMending;
    };
    const auto At = [&](const FActor& A) { return Data.Cell(int(std::round(A.X)), int(std::round(A.Y))); };
    // Walk updated ECS positions this tick. The public snapshot still holds
    // the pre-movement cells, so use ordered live handles for the entire pass.
    for (const auto& [Id, Entity] : Live)
    {
        const auto& A = Get(Id);
        const auto& R = Type(A);
        if (A.HP <= 0 || A.Riding || R.Building || R.Air || A.Team < 0 || A.Egress.Plant) continue;
        if (A.Clearance >= 0)
        {
            Reserved.insert(A.Clearance);
            continue;
        }
        if (A.Moving && !Fixed(Id)) continue;
        const auto* Cell = At(A);
        if (!Cell) continue;
        auto& Held = Busy[Key(Cell->X, Cell->Y)];
        if (!Held.empty() && Get(Held.front()).Team != A.Team) continue;
        const auto Separate = [&](int Other) {
            const auto& B = Get(Other);
            return Type(B).Foot && std::hypot(B.X - A.X, B.Y - A.Y) > .28f;
        };
        if (Held.empty() || (R.Foot && Held.size() < 3 && std::all_of(Held.begin(), Held.end(), Separate)))
            Held.push_back(Id);
        else if (!Fixed(Id))
            Displaced.push_back(Id);
        else if (std::none_of(Held.begin(), Held.end(), Fixed))
        {
            Displaced.insert(Displaced.end(), Held.begin(), Held.end());
            Held.assign(1, Id);
        }
    }

    for (int Id : Displaced)
    {
        auto& A = Get(Id);
        const auto& R = Type(A);
        const auto* Start = At(A);
        const auto& O = Orders(Id);
        auto& Route = Routes[Id];
        const int Target = O.Target ? O.Target : O.Force ? 0 : Route.Focus;
        const auto* Victim = Live.contains(Target) ? &Get(Target) : nullptr;
        if (Victim && (Victim->HP <= 0 || Victim->Riding)) Victim = nullptr;
        const auto* Point = O.Force && !O.Target ? Data.Cell(O.X, O.Y) : nullptr;
        const auto* Weapon = Victim || Point ? WeaponFor(A, Victim, Point) : nullptr;
        const float X = Victim ? Victim->X : float(O.X), Y = Victim ? Victim->Y : float(O.Y);
        const float Range = Weapon ? (Weapon->Spawner && Weapon->Range < 0 ? R.Range : Weapon->Range) : 0.f;
        const float Limit = Range + (Victim ? Type(*Victim).Radius : 0.f);
        const bool InRange = Weapon && std::hypot(A.X - X, A.Y - Y) <= Limit;

        // Same breadth-first order as world.js around(c,1), then landLink.
        // Busy cells can be crossed but never used as new resting places.
        std::vector<const FCell*> Queue{Start};
        std::set<int> Visited{Key(Start->X, Start->Y)};
        for (std::size_t I = 0; I < Queue.size() && A.Clearance < 0; ++I)
        {
            const auto* C = Queue[I];
            for (int U = C->X - 1; U <= C->X + 1 && A.Clearance < 0; ++U)
                for (int V = C->Y - 1; V <= C->Y + 1; ++V)
                {
                    const int K = Key(U, V);
                    if (Visited.contains(K) || std::abs(U - Start->X) > 5 || std::abs(V - Start->Y) > 5) continue;
                    const auto* Next = Data.Cell(U, V);
                    if (!CanSettle(Data, Blocked, R, Next) || (!R.Amphibious && std::abs(C->H - Next->H) > 1))
                        continue;
                    if (U != C->X && V != C->Y && Foundation(Data, Blocked, Data.Cell(U, C->Y)) &&
                        Foundation(Data, Blocked, Data.Cell(C->X, V)))
                        continue;
                    Visited.insert(K);
                    Queue.push_back(Next);
                    if (Busy.contains(K) || Reserved.contains(K) || (InRange && std::hypot(U - X, V - Y) > Limit))
                        continue;
                    A.Clearance = K;
                    A.ClearUntil = World.Frame + 150;
                    Reserved.insert(K);
                    ResetRoute(Route);
                    break;
                }
        }
    }
}
} // namespace Maho::Skirmish
