#pragma once
#include "Gameplay/ScenarioRandom.h"
#include "Model/Match.h"

namespace Maho::Skirmish
{
void CreditBuild(FHouse& House);
void CreditLoss(FHouse& House, const FRule& Victim);
int CreditKill(FView& World, int SourceTeam, int VictimTeam, const FRule& Victim, int VictimRank);
void CreditCapture(FView& World, int SourceTeam, int VictimTeam, const FRule& Target);
void TallyScores(FView& World, FScenarioRandom& Random);
int DepositOre(const FCatalog& Data, FHouse& House, FActor& Miner, int Team, int Level);
} // namespace Maho::Skirmish
