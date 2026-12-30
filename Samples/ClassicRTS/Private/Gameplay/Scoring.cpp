#include "Gameplay/Scoring.h"
#include "Gameplay/Battle.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>

namespace Maho::Skirmish
{
namespace
{
// Web match.js applies |0 at specific points. Keep the intended signed
// result even when a late-game score crosses the signed 32-bit limit.
int SignedWord(std::int64_t Value)
{
    return std::bit_cast<std::int32_t>(std::uint32_t(Value));
}

bool Counted(const FRule& R)
{
    return !R.Building || !R.Insignificant;
}
} // namespace

void CreditBuild(FHouse& House)
{
    ++House.Constructed;
}

void CreditLoss(FHouse& House, const FRule& Victim)
{
    if (Counted(Victim)) ++House.Losses;
}

int CreditKill(FView& World, int SourceTeam, int VictimTeam, const FRule& Victim, int VictimRank)
{
    if (SourceTeam == VictimTeam || unsigned(SourceTeam) >= World.Houses.size()) return 0;
    auto& H = World.Houses[SourceTeam];
    const int Value = Victim.Cost * (1 + std::min(2, VictimRank));
    H.KillPoints = SignedWord(std::int64_t(H.KillPoints) + Value);
    if (Counted(Victim)) ++H.Kills;
    return Value;
}

void CreditCapture(FView& World, int SourceTeam, int VictimTeam, const FRule& Target)
{
    if (SourceTeam == VictimTeam || unsigned(SourceTeam) >= World.Houses.size()) return;
    auto& H = World.Houses[SourceTeam];
    H.KillPoints = SignedWord(std::int64_t(H.KillPoints) + Target.Cost);
    ++H.Kills;
}

void FBattleFeature::CombatLoss(int Id, int Team, int Source)
{
    // Sales, consumed engineers, riders lost with a transport and changes
    // of form don't reach this path. Retiring an ECS row is not a kill.
    auto& B = Get(Id);
    if (B.Parasite) DetachParasite(Id);
    if (Type(B).Wall) return;
    if (B.Team >= 0) CreditLoss(World.Houses[B.Team], Type(B));
    const int Value = CreditKill(World, Team, B.Team, Type(B), Rank(B));
    if (Value <= 0 || !Live.contains(Source)) return;
    auto& Killer = Get(Source);
    const auto& Rule = Type(Killer);
    const int Before = Rank(Killer);
    if (!Rule.Trainable || Before >= Data.VeteranCap) return;
    const double Cap = double(Rule.Cost) * Data.VeteranRatio * Data.VeteranCap;
    Killer.Experience = std::min(Cap, Killer.Experience + Value);
    if (Rank(Killer) != Before) Killer.LastSightCell = -1;
}

int DepositOre(const FCatalog& Data, FHouse& House, FActor& Miner, int Team, int Level)
{
    if (Miner.Cargo <= 0) return 0;
    // The saved load has a quantity and a combined price. Unload one bin
    // per visit, processing ordinary ore before any remaining gems.
    const int Delta = Data.GemValue - Data.OreValue;
    const int Gems = Delta ? std::clamp(int(std::round(double(Miner.CargoValue - Miner.Cargo * Data.OreValue) /
                                                      Delta)), 0, Miner.Cargo) : 0;
    const bool Gold = Miner.Cargo > Gems;
    const int Quantity = Gold ? Miner.Cargo - Gems : Gems;
    const int Price = Gold ? Data.OreValue : Data.GemValue;
    const int Physical = House.Powered() ? House.Purifiers : 0;
    const int Virtual = Team || House.Computer ? Data.VirtualPurifiers[std::clamp(Level, 1, 3) - 1] : 0;
    const double Extra = double(Quantity) * (Physical + Virtual) * Data.PurifierBonus;
    const int Cash = Quantity * Price + int(Extra * Price);
    House.Cash += Cash;
    House.Income += Cash;
    House.OrePoints += Quantity * 5 + int(Extra * 5);
    Miner.Cargo -= Quantity;
    Miner.CargoValue = Miner.Cargo * Data.GemValue;
    return Cash;
}

void TallyScores(FView& World, FScenarioRandom& Random)
{
    for (auto& H : World.Houses)
    {
        const int Raw = std::max(0, SignedWord(H.KillPoints + H.OrePoints));
        const int Half = Raw / 2;
        H.Score = Raw;
        if (!H.DefeatFrame)
        {
            const int Bonus = Half + Random.Draw(Raw - Half + 1);
            H.Score = SignedWord(std::int64_t(Raw) + Half + Bonus);
        }
    }
}

bool SurrenderAvailable(const FView& View)
{
    return View.Winner < 0 && std::none_of(View.Houses.begin(), View.Houses.end(),
                                           [](const auto& H) { return H.DefeatFrame > 0; });
}

std::array<int, 2> ScoreOrder(const FView& View)
{
    return View.Houses[1].Score > View.Houses[0].Score ? std::array{1, 0} : std::array{0, 1};
}

std::string MatchDuration(int Frame)
{
    const int Seconds = std::clamp(Frame / 15, 0, 359999);
    char Buffer[16]{};
    std::snprintf(Buffer, sizeof(Buffer), "%02d:%02d:%02d", Seconds / 3600, Seconds / 60 % 60, Seconds % 60);
    return Buffer;
}
} // namespace Maho::Skirmish
