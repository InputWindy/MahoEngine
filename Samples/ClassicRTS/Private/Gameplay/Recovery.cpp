#include "Gameplay/Recovery.h"
#include "Gameplay/Battle.h"

#include <algorithm>

namespace Maho::Skirmish
{
namespace
{
bool Owned(const FCatalog& Data, const FActor& A, int Team)
{
    return A.Team == Team && A.HP > 0 && !A.Riding && !Data.Rules[A.Type].Payload;
}
bool SaleCandidate(const FRule& R, const FActor& A)
{
    return R.Building && R.Sellable && !A.Build && !A.Selling && !R.Civic && !R.TickTank;
}
bool Producer(const FRule& R)
{
    return !R.Factory.empty() && R.Factory != "none" && R.Factory != "<none>";
}
int Value(const FRule& R, const FActor& A)
{
    return A.Span ? 0 : R.ComputerSellValue;
}
} // namespace

FRecoveryDecision CheckLiquidation(const FCatalog& Data, FView& World, int Team, FScenarioRandom& Random)
{
    auto& H = World.Houses.at(Team);
    if (H.Liquidating) return {.Active = true};
    if (World.Frame < H.LiquidationPoll) return {};
    // The poll itself consumes a scenario draw even with a working factory.
    H.LiquidationPoll = World.Frame + 106 + Random.Draw(7);
    const int Margin = H.LastBaseHit + 900;
    if (Margin != World.Frame) H.UnderAttack = Margin > World.Frame;
    if (H.UnderAttack || World.Frame <= 900) return {};
    FRecoveryDecision Result;
    for (const auto& A : World.Actors)
    {
        if (!Owned(Data, A, Team)) continue;
        const auto& R = Data.Rules[A.Type];
        if (Producer(R) || (R.Id.ends_with("MCV") && !R.DeploysInto.empty())) return {};
        if (SaleCandidate(R, A)) Result.Sell.push_back(A.Serial);
    }
    H.Liquidating = Result.Active = !Result.Sell.empty();
    return Result;
}

FRecoveryDecision RecoverEconomy(const FCatalog& Data, FView& World, const FOptions& Options, int Team)
{
    auto& H = World.Houses.at(Team);
    if (!H.Income && World.Frame < 5000) return {};
    const auto& Side = Data.Factions[FactionIndex(H.Country)];
    const bool HasRef = H.Tech.contains("PROC");
    const FActor* Backup = nullptr;
    bool Pending = false;
    const auto& Power = H.AlternatePower ? Data.BasePlan.at(H.Country).front() : Side.Power;
    for (const auto& A : World.Actors)
    {
        if (!Owned(Data, A, Team)) continue;
        const auto& R = Data.Rules[A.Type];
        if (HasRef && R.Miner) return {};
        Pending |= A.Selling > 0 || (A.Build && R.Id == Side.Ref);
        if (!SaleCandidate(R, A) || R.Id == Side.Ref || R.Id == Side.Factory || R.Id == Power ||
            std::any_of(Data.Factions.begin(), Data.Factions.end(), [&](const auto& F) { return R.Id == F.Yard; }))
            continue;
        // Stable order: avoid a producer first, then maximize the sale value.
        if (Backup)
        {
            const auto& Old = Data.Rules[Backup->Type];
            if (Producer(Old) != Producer(R) ? Producer(R) : Value(Old, *Backup) >= Value(R, A)) continue;
        }
        Backup = &A;
    }
    if (Pending) return {.Active = true};
    const auto& Want = Data.Rule(HasRef && H.Tech.contains("FACTORY") ? Data.Rule(Side.Ref).FreeUnit : Side.Ref);
    const auto Type = int(&Want - Data.Rules.data());
    auto& Lane = H.Queues.at(Want.Lane);
    const bool Retain = !Lane.empty() && Lane.front().Type == Type;
    if (!Retain && !Available(Data, World, Options, Team, Type)) return {};
    for (auto& Queue : H.Queues)
    {
        const bool Keep = !Queue.empty() && Queue.front().Type == Type;
        while (Queue.size() > std::size_t(Keep))
        {
            H.Cash += Queue.back().Paid;
            Queue.pop_back();
        }
    }
    FRecoveryDecision Result{.Active = true, .NewOrder = Retain ? -1 : Type};
    if (Backup && H.Cash + (Retain ? Lane.front().Paid : 0) < Want.Cost)
        Result.Sell.push_back(Backup->Serial);
    return Result;
}

void FBattleFeature::ManageEconomy(int Team)
{
    // The Lua poll was scheduled from the preceding snapshot. Evaluate its
    // spending decisions here, after factory deliveries and before AI orders.
    Refresh();
    auto& H = World.Houses[Team];
    const auto& F = Side(Team);
    if (Data.BasePlan[H.Country].front() != F.Power && !H.Tech.contains(F.Power) &&
        std::none_of(H.Queues[0].begin(), H.Queues[0].end(), [&](const FJob& J) {
            return Data.Rules[J.Type].Id == F.Power;
        }))
        H.AlternatePower = true;
    auto Decision = CheckLiquidation(Data, World, Team, Random);
    H.Recovering = false;
    if (!Decision.Active)
    {
        Decision = RecoverEconomy(Data, World, Options, Team);
        H.Recovering = Decision.Active;
    }
    for (int Serial : Decision.Sell) Execute({EAction::Sell, Team, Serial});
    if (Decision.NewOrder >= 0) Execute({EAction::Order, Team, 0, Decision.NewOrder});
    if (H.Recovering && !H.Queues[0].empty() && H.Queues[0].front().Step == 54)
        Execute({EAction::Place, Team, 0, H.Queues[0].front().Type});
}

void FBattleFeature::BuildBase(int Team)
{
    auto& H = World.Houses[Team];
    const auto& F = Side(Team);
    for (int Lane : {0, 1})
        if (!H.Queues[Lane].empty() && H.Queues[Lane].front().Step == 54)
            Execute({EAction::Place, Team, 0, H.Queues[Lane].front().Type});
    if (!H.Tech.contains(F.Yard)) return;
    const auto Count = [&](std::string_view Name) {
        return std::count_if(World.Actors.begin(), World.Actors.end(), [&](const FActor& A) {
            return Owned(Data, A, Team) && Type(A).Id == Name;
        });
    };
    const auto Ready = [&](int Id) { return Available(Data, World, Options, Team, Id); };
    if (H.Queues[0].empty())
    {
        const auto& Plan = Data.BasePlan.at(H.Country);
        const auto& Power = H.AlternatePower ? Plan.front() : F.Power;
        int Next = -1;
        for (std::size_t I = 0; I < Plan.size(); ++I)
        {
            const auto& Name = I ? Plan[I] : Power;
            if (!Count(Name) && Ready(Index(Name)))
            {
                Next = Index(Name);
                break;
            }
        }
        const bool Pending = std::any_of(World.Actors.begin(), World.Actors.end(), [&](const auto& A) {
            return A.Team == Team && A.Build && Type(A).Power > 0;
        });
        if (H.Capacity - H.Drain < Data.PowerSurplus && !Pending && Count(Power) && Ready(Index(Power)))
            Next = Index(Power);
        if (Next < 0 && H.Tech.contains("TECH") && H.Cash > 4800 && Options.Level > 1 &&
            Count(F.Ref) < 2 && Ready(Index(F.Ref)))
            Next = Index(F.Ref);
        if (Next >= 0 && (H.Cash >= Data.Rules[Next].Cost || H.Income || !Count(F.Ref)))
            Execute({EAction::Order, Team, 0, Next});
    }
    if (Options.Super && H.Queues[1].empty() && H.Cash > 1200 && Count(F.Ref) && (H.Income || H.Cash > 3200) &&
        !Count(F.Super) && Ready(Index(F.Super)))
        Execute({EAction::Order, Team, 0, Index(F.Super)});
}
} // namespace Maho::Skirmish
