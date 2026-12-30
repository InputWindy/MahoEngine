#include "Gameplay/Deployment.h"
#include "Gameplay/Battle.h"

#include <algorithm>
#include <cmath>

namespace Maho::Skirmish
{
bool TransformArmor(const FCatalog& Data, const FView& View, FActor& A, FOrders& Orders)
{
    if (A.Team < 0 || A.HP <= 0 || A.Build || A.Selling || A.Riding || A.Parasite) return false;
    const auto& R = Data.Rules.at(A.Type);
    if (!R.DeployTank || R.Cost <= 0) return false;
    const auto* Next = Data.Find(R.TickTank ? R.UndeploysInto : R.DeploysInto);
    if (!Next || !Next->DeployTank || Next->TickTank == R.TickTank) return false;
    const auto* Cell = Data.Cell(int(std::round(A.X)), int(std::round(A.Y)));
    const int Type = int(Next - Data.Rules.data());
    if (!Cell || (Next->Building && !CanPlace(Data, View, A.Team, Type, Cell->X, Cell->Y, A.Serial)))
        return false;

    // The Web code replaces a JS object and remaps every reference. Keeping
    // the entity and serial here preserves projectiles, groups and queued
    // targets in one operation, even between two orders in the same tick.
    FActor Converted{A.Serial, A.Team, Type};
    Converted.X = float(Cell->X);
    Converted.Y = float(Cell->Y);
    Converted.HP = std::max(1, ScaleByHealth(A.HP, R.Strength, Next->Strength));
    Converted.Experience = A.Experience * Next->Cost / R.Cost;
    Converted.Direction = Next->Building ? AtlasHeading(0) : A.Direction;
    Converted.Build = Next->Building ? Next->BuildUp : 0;
    Converted.DeployAt = View.Frame;
    Converted.Cooldown = A.Cooldown;
    Converted.Shield = A.Shield;
    Converted.SpeedBonus = A.SpeedBonus;
    Converted.PowerBonus = A.PowerBonus;
    Converted.ArmorBonus = A.ArmorBonus;
    A = Converted;

    // A target or a forced ground point survives conversion, a movement
    // destination does not. Mobile armor can resume pursuing a live target.
    if (Orders.Target || Orders.Force)
    {
        const bool Pursue = !Next->Building && Orders.Target && Actor(View, Orders.Target);
        Orders = {.Target = Orders.Target, .X = Orders.X, .Y = Orders.Y, .Moving = Pursue,
                  .Assault = Pursue, .Force = Orders.Force};
    }
    else Orders = {};
    return true;
}

bool FBattleFeature::DeployArmor(int Id)
{
    auto& A = Get(Id);
    if (A.Egress.Plant || !TransformArmor(Data, World, A, Orders(Id))) return false;
    Waypoints.erase(Id);
    auto& Route = Routes[Id];
    const int Focus = Route.Focus;
    Route = {};
    Route.Focus = Focus;
    const bool Building = Type(A).Building;
    if (!A.Team)
    {
        World.Effects.push_back({A.X, A.Y, 0, "", Building ? "uplace" : "ucommand", 0, 0, 8, Id});
        if (Building) Announce("建造中");
    }
    Refresh();
    Recount(A.Team);
    return true;
}

void FBattleFeature::GuardArmor(int Team)
{
    // Collect IDs first. A successful deployment refreshes World.Actors.
    // Only the idle reserve participates, never an active move or attack.
    std::vector<int> Candidates;
    for (const auto& [Id, Entity] : Live)
    {
        const auto& A = Get(Id);
        const auto& R = Type(A);
        if (A.Team != Team || !R.DeployTank || R.Building || A.HP <= 0 || A.Moving ||
            A.Build || A.Selling || A.Riding || A.Clearance >= 0) continue;
        const auto& O = Orders(Id);
        if (O.Guard || O.Moving || O.Force || O.Target || Waypoints.contains(Id)) continue;
        const auto It = Routes.find(Id);
        if (It == Routes.end() || !Live.contains(It->second.Focus)) continue;
        const auto& B = Get(It->second.Focus);
        const auto& T = Type(B);
        if (B.HP <= 0 || B.Team < 0 || B.Team == Team || B.Riding || T.Kind != 'V' ||
            T.Air || T.Boat || !World.Detected(Data, B, Team)) continue;
        const auto* W = WeaponFor(A, &B);
        if (W && std::hypot(A.X - B.X, A.Y - B.Y) <= W->Range + T.Radius) Candidates.push_back(Id);
    }
    for (int Id : Candidates) DeployArmor(Id);
}
} // namespace Maho::Skirmish
