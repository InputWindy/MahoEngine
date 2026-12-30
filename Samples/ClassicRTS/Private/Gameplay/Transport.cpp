#include "Gameplay/Battle.h"

#include <algorithm>
#include <cmath>

namespace Maho::Skirmish
{
void FBattleFeature::DeployInfantry(int Id)
{
    auto& A = Get(Id);
    const auto& R = Type(A);
    if (R.DeployFire && R.Secondary == "PsiWave")
    {
        const auto* W = Data.Weapon(R.Secondary);
        if (A.Cooldown || !W) return;
        Impacts.push_back({World.Frame, A.Team, Id, 0, A.X, A.Y, W, W->Damage});
        A.Cooldown = W->Reload;
        World.Effects.push_back({A.X, A.Y, 0, "ring1", "", 0, 0, 27});
    }
    else
    {
        A.Stance = !A.Stance;
        A.DeployAt = World.Frame;
    }
    A.Moving = false;
    Orders(Id) = {};
    Routes.erase(Id);
}

// Return true while contact must continue. The admission tick starts a
// per-unit timer. No credits are debited, even for the last partial step.
bool TreatPatient(const FCatalog& Data, FActor& A, FOrders& O, FActor& B)
{
    if (!HospitalPatient(Data, A, B)) return false;
    if (!O.Wait)
    {
        if (B.Ammo > 0) --B.Ammo;
        O.Wait = 1;
        return true;
    }
    if (++O.Wait - 1 < Data.HospitalInterval) return true;
    const auto Full = Data.Rules[A.Type].Strength;
    A.HP = std::min(Full, A.HP + Data.HospitalStep);
    O.Wait = A.HP < Full ? 1 : 0;
    return A.HP < Full;
}

int FBattleFeature::TeslaCharge(int TowerId)
{
    const auto& Tower = Get(TowerId);
    int Count = 0;
    // Sample current orders at the tower's visit. A pulse from a unit
    // later in the same frame first affects the next visit.
    for (const auto& [Id, Entity] : Live)
    {
        auto& A = Get(Id);
        if (A.BoostTarget != TowerId) continue;
        const auto& O = Orders(Id);
        if (A.BoostUntil > World.Frame && A.HP > 0 && !A.Riding && A.Team == Tower.Team &&
            O.Interact && O.Target == TowerId)
            ++Count;
        else
            A.BoostTarget = A.BoostUntil = 0;
    }
    return Count;
}

void FBattleFeature::Interact(int Id)
{
    auto& A = Get(Id);
    auto& O = Orders(Id);
    if (Live.contains(O.Target))
    {
        auto& B = Get(O.Target);
        const auto& T = Type(B);
        if (O.Escort)
        {
            if (B.HP > 0 && !B.Riding && A.Team == B.Team)
            {
                O.X = int(std::round(B.X));
                O.Y = int(std::round(B.Y));
                Walk(Id, O.X, O.Y, T.Radius + .9f);
                return;
            }
            O = {};
            Routes.erase(Id);
            return;
        }
        if (T.Hospital || ServicePair(Data, A, B))
        {
            const bool Eligible = T.Hospital ? HospitalPatient(Data, A, B) : CanInteract(Data, A, B);
            if (Eligible)
            {
                if (!Walk(Id, int(B.X), int(B.Y), T.Radius + .9f) || A.Moving) return;
                // The customer's order holds the slot. Stop, death or a new
                // order releases it without a second timer on the building.
                if (!O.Wait)
                    for (const auto& [Other, Entity] : Live)
                    {
                        if (Other == Id) continue;
                        const auto& Job = Orders(Other);
                        if (!Job.Interact || Job.Target != B.Serial || Job.Wait <= 0) continue;
                        const auto& Customer = Get(Other);
                        if (Customer.HP > 0 && !Customer.Riding && Customer.Team == B.Team) return;
                    }
                if (T.Hospital)
                {
                    const int Before = A.HP;
                    const bool Continue = TreatPatient(Data, A, O, B);
                    if (A.HP > Before) B.ServiceUntil = World.Frame + 18;
                    if (Continue) return;
                }
                else if (!O.Wait)
                {
                    // Detach on admission, even at full health and zero cash.
                    if (A.Parasite) DetachParasite(Id, true);
                    O.Wait = 1;
                    return;
                }
                else
                {
                    if (++O.Wait - 1 < Data.UnitRepairInterval) return;
                    O.Wait = 1;
                    auto& Cash = World.Houses[A.Team].Cash;
                    const auto& R = Type(A);
                    if (Cash >= R.UnitRepairCost)
                    {
                        // The final partial heal still costs a whole step.
                        Cash -= R.UnitRepairCost;
                        A.HP = std::min(R.Strength, A.HP + Data.RepairStep);
                        B.ServiceUntil = World.Frame + 18;
                        if (A.HP < R.Strength) return;
                    }
                }
            }
        }
        else if (CanInteract(Data, A, B) && !CanReleaseByWave(Data, A, B))
        {
            if (T.Overpowerable && Type(A).Secondary == "AssaultBolt")
            {
                const auto* Bolt = Data.Weapon(Type(A).Secondary);
                if (!Bolt)
                {
                    O = {};
                    Routes.erase(Id);
                    return;
                }
                // Web moveTo finishes a movement tick before checking
                // contact again. Walk also reports a just-completed step.
                if (!Walk(Id, int(B.X), int(B.Y), T.Radius + Bolt->Range - .08f) || A.Moving || A.Cooldown)
                    return;
                A.Cooldown = Bolt->Reload;
                A.BoostTarget = B.Serial;
                A.BoostUntil = World.Frame + A.Cooldown + 2;
                A.FiringUntil = World.Frame + 10;
                Beam(A, B.X, B.Y, 10, "charge");
                return;
            }
            O.X = int(std::round(B.X));
            O.Y = int(std::round(B.Y));
            if (CanMend(Data, A, B))
            {
                if (const auto* W = Data.Weapon("RepairBullet"))
                {
                    // Test the moving vehicle's actual position. A rounded
                    // destination cell alone can put it in range too early.
                    const float Reach = T.Radius + W->Range;
                    if (std::hypot(B.X - A.X, B.Y - A.Y) > Reach)
                    {
                        const float Offset = std::hypot(B.X - O.X, B.Y - O.Y);
                        Walk(Id, O.X, O.Y, std::max(0.f, Reach - .08f - Offset));
                        return;
                    }
                    Routes.erase(Id);
                    if (A.Cooldown) return;
                    A.Cooldown = W->Reload;
                    A.FiringUntil = World.Frame + 10;
                    if (B.Parasite) DetachParasite(B.Serial, true);
                    B.HP = std::min(T.Strength, B.HP - W->Damage);
                    B.ServiceUntil = World.Frame + 19;
                    Beam(A, B.X, B.Y, 10, "mend");
                    if (B.HP < T.Strength) return;
                }
            }
            else
            {
                if (!Walk(Id, O.X, O.Y, T.Radius + .9f)) return;
                A.Riding = B.Serial;
                A.Moving = false;
                A.LastSightCell = -1;
                B.Passengers.Ids.at(B.Passengers.Count++) = Id;
                B.Taken += Type(A).Size;
                if (B.Passengers.size() == 1) B.IFVMode = Type(A).IFVMode;
                if (T.CanBeOccupied)
                {
                    B.Team = A.Team;
                    B.LastSightCell = -1;
                }
                Waypoints.erase(Id);
                if (!A.Team) Announce(T.Name + (T.CanBeOccupied ? " 已進駐" : " 已登車"));
            }
        }
    }
    O = {};
    Routes.erase(Id);
    if (Waypoints.contains(Id)) NextOrder(Id);
}

const FCell* FBattleFeature::FreeExit(const FActor& A, const FActor& Origin, int Radius)
{
    const int X = int(std::round(Origin.X)), Y = int(std::round(Origin.Y));
    const auto& R = Type(A);
    // Recompute occupancy since unloading can run before the tick's path
    // occupancy mask has been built, and also as a damage reaction.
    std::set<int> Buildings, Busy;
    for (const auto& [Serial, Entity] : Live)
    {
        const auto& B = Get(Serial);
        if (Serial == A.Serial || B.HP <= 0 || B.Riding) continue;
        const auto& T = Type(B);
        const int U = int(std::round(B.X)), V = int(std::round(B.Y));
        if (!T.Building) Busy.emplace(Key(U, V));
        else
            for (int I = 0; I < T.Width; ++I)
                for (int J = 0; J < T.Height; ++J)
                    Buildings.emplace(Key(U + I - (T.Width - 1) / 2, V + J - (T.Height - 1) / 2));
    }
    const auto Free = [&](const FCell* C) {
        return Traversable(R, C) && !Buildings.contains(Key(C->X, C->Y));
    };
    const auto HasExit = [&](const FCell& C) {
        for (int I = C.X - 1; I <= C.X + 1; ++I)
            for (int J = C.Y - 1; J <= C.Y + 1; ++J)
            {
                const auto* N = Data.Cell(I, J);
                if (!Free(N) || N == &C || (!R.Amphibious && std::abs(N->H - C.H) > 1)) continue;
                if (!Buildings.contains(Key(C.X, J)) || !Buildings.contains(Key(I, C.Y))) return true;
            }
        return false;
    };
    const FCell* Exit = nullptr;
    double Best = 100;
    for (int I = X - Radius; I <= X + Radius; ++I)
        for (int J = Y - Radius; J <= Y + Radius; ++J)
        {
            const auto* C = Data.Cell(I, J);
            if (!Free(C)) continue;
            const double Score = std::hypot(I - Origin.X, J - Origin.Y) + (Busy.contains(Key(I, J)) ? 8 : 0);
            if (Score >= Best || !HasExit(*C)) continue;
            Best = Score;
            Exit = C;
        }
    return Exit;
}

void FBattleFeature::Unload(int Id)
{
    auto& Carrier = Get(Id);
    const auto Incoming = Carrier.Passengers;
    Carrier.Passengers = {};
    Carrier.Taken = Carrier.IFVMode = Carrier.NextSoldier = 0;
    for (int Passenger : Incoming)
    {
        auto& A = Get(Passenger);
        const auto& R = Type(A);
        const auto* Exit = FreeExit(A, Carrier, 5);
        if (!Exit)
        {
            Carrier.Passengers.Ids.at(Carrier.Passengers.Count++) = Passenger;
            Carrier.Taken += R.Size;
            if (Carrier.Passengers.size() == 1) Carrier.IFVMode = R.IFVMode;
            continue;
        }
        A.Riding = 0;
        A.X = float(Exit->X);
        A.Y = float(Exit->Y);
        A.LastSightCell = -1;
        Orders(Passenger) = {};
        Routes.erase(Passenger);
    }
    if (Type(Carrier).CanBeOccupied && Carrier.Passengers.empty())
    {
        Carrier.Team = -1;
        Carrier.LastSightCell = -1;
        Orders(Id) = {};
        Routes.erase(Id);
    }
}
} // namespace Maho::Skirmish
