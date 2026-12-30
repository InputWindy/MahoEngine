#pragma once
#include "Gameplay/ScenarioRandom.h"
#include "Model/Match.h"

namespace Maho::Skirmish
{
// Recovery can take over spending without issuing a new order, for example
// while a refinery is going up or a sale is still in progress.
struct FRecoveryDecision
{
    bool Active{};
    int NewOrder{-1};
    std::vector<int> Sell;
};

FRecoveryDecision CheckLiquidation(const FCatalog& Data, FView& World, int Team, FScenarioRandom& Random);
FRecoveryDecision RecoverEconomy(const FCatalog& Data, FView& World, const FOptions& Options, int Team);
} // namespace Maho::Skirmish
