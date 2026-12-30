#include "Gameplay/Intelligence.h"
#include "Gameplay/Battle.h"

#include <algorithm>
#include <cmath>

namespace Maho::Skirmish
{
FInfiltration ApplyInfiltration(const FCatalog& Data, FView& World, FActor& Unit, const FActor& Site)
{
    if (Unit.HP <= 0 || Unit.Riding || Site.HP <= 0 || Unit.Team == Site.Team ||
        Unit.Team < 0 || Site.Team < 0 || !Data.Rules.at(Unit.Type).Agent)
        return {};
    const auto& R = Data.Rules.at(Site.Type);
    if (!R.Building || !R.Spyable) return {};

    auto& Attacker = World.Houses.at(Unit.Team);
    auto& Victim = World.Houses.at(Site.Team);
    const auto Member = [&](std::string_view Group) {
        const auto It = Data.Groups.find(Group);
        return It != Data.Groups.end() && std::find(It->second.begin(), It->second.end(), R.Id) != It->second.end();
    };
    FInfiltration Result{true, false, "間諜滲透成功"};
    if (Member("PROC"))
    {
        const int Amount = int(std::trunc(Victim.Cash * Data.SpyMoneyStealPercent));
        Victim.Cash -= Amount;
        Attacker.Cash += Amount;
        Result.Feedback = "獲得資金 $" + std::to_string(Amount);
    }
    if (Member("TECH"))
    {
        Attacker.Espionage[FactionIndex(Victim.Country)] = true;
        Result.Feedback = "獲得科技";
    }
    if (Member("POWER"))
    {
        Victim.OutageUntil = World.Frame + Data.SpyPowerBlackout;
        Result.Feedback = "敵軍電力中斷";
    }
    if (Member("BARRACKS"))
    {
        Attacker.TrainedInfantry = true;
        Result.Feedback = "步兵訓練升級";
    }
    if (Member("FACTORY"))
    {
        Attacker.TrainedVehicles = true;
        Result.Feedback = "車輛訓練升級";
    }
    if (Member("RADAR") && !Site.Team)
    {
        Victim.CrateVision = false;
        std::fill(World.Explored.begin(), World.Explored.end(), std::uint8_t{});
        Result.ResetFog = true;
    }
    for (const auto* Name : {&R.SuperWeapon, &R.SuperWeapon2})
    {
        auto Charge = Victim.Charge.find(*Name);
        if (Charge == Victim.Charge.end()) continue;
        if (const auto* Ability = Data.Special(*Name); Ability && Ability->Disableable)
        {
            Charge->second = 0;
            Result.Feedback = "超級武器充能重置";
        }
    }
    Unit.Consumed = true;
    Unit.HP = 0;
    return Result;
}

void FBattleFeature::Infiltrate(int Id)
{
    auto& O = Orders(Id);
    auto& A = Get(Id);
    if (Live.contains(O.Target))
    {
        const auto& B = Get(O.Target);
        const auto& R = Type(B);
        if (A.Team != B.Team && B.Team >= 0 && B.HP > 0 && R.Building && R.Spyable && Type(A).Agent)
        {
            if (!Walk(Id, int(std::round(B.X)), int(std::round(B.Y)), R.Radius + .9f)) return;
            const auto Result = ApplyInfiltration(Data, World, A, B);
            if (Result.Success)
            {
                Recount(B.Team);
                if (Result.ResetFog)
                {
                    // A stationary observer must reveal its own area again.
                    for (const auto& [Serial, Entity] : Live)
                        if (!Get(Serial).Team) Get(Serial).LastSightCell = -1;
                    Explore();
                }
                if (!A.Team) Announce(Result.Feedback);
                else Announce(Result.ResetFog ? "雷達地圖重置" : "敵軍間諜滲透成功");
                World.Effects.push_back({A.X, A.Y, 0, "hit", "ubonus", 0, 0, 8, Id, B.Serial});
            }
        }
    }
    O = {};
    Routes.erase(Id);
}
} // namespace Maho::Skirmish
