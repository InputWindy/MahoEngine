#include "Gameplay/Recovery.h"
#include "Tests/Smoke.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyRecovery(const FCatalog& Data, const std::filesystem::path& Content)
{
    std::ifstream Input(Content / "recovery.tsv");
    int Rescue{}, Closing{}, Active{};
    std::string Row;
    while (std::getline(Input, Row))
    {
        std::istringstream In(Row);
        FView Scene;
        auto& H = Scene.Houses[1];
        H.Computer = true;
        std::string Name;
        char Mode{};
        unsigned Seed{};
        int Units{}, Jobs{};
        In >> Name >> Mode >> H.Country >> Scene.Frame >> H.Income >> H.Cash >> H.LastBaseHit >>
            H.UnderAttack >> H.LiquidationPoll >> H.Liquidating >> Seed >> Units;
        auto Check = [&](bool Pass, const char* Field) {
            if (!Pass || !In) throw std::runtime_error("recovery " + Name + ": " + Field);
        };
        Check((Mode == 'R' || Mode == 'L') && Units >= 0 && Units < 100, "header");
        for (int I = 1; I <= Units; ++I)
        {
            std::string Id;
            int Build{}, Selling{};
            In >> Id >> Build >> Selling;
            const auto& R = Data.Rule(Id);
            FActor A{I, 1, int(&R - Data.Rules.data()), R.Strength, Build};
            A.Selling = Selling;
            Scene.Actors.push_back(A);
            if (!R.Building || Build) continue;
            H.Tech.insert(Id);
            for (const auto& [Group, Members] : Data.Groups)
                if (std::find(Members.begin(), Members.end(), Id) != Members.end()) H.Tech.insert(Group);
        }
        H.AlternatePower = H.Country == 7 && H.Tech.contains("NAPOWR") && !H.Tech.contains("CAPOWR");
        In >> Jobs;
        Check(Jobs >= 0 && Jobs < 100, "jobs");
        for (int I = 0; I < Jobs; ++I)
        {
            std::string Id;
            int Lane{}, Paid{};
            In >> Lane >> Id >> Paid;
            H.Queues.at(Lane).push_back({int(&Data.Rule(Id) - Data.Rules.data()), 0, Paid});
        }
        FScenarioRandom Random;
        Random.Seed(Seed);
        const auto D = Mode == 'L' ? CheckLiquidation(Data, Scene, 1, Random)
                                   : RecoverEconomy(Data, Scene, FOptions{}, 1);
        bool Required{}, Attack{}, Closed{};
        int Cash{}, Poll{};
        In >> Required >> Cash >> Attack >> Poll >> Closed;
        Check(Required == D.Active, "active");
        Check(Cash == H.Cash, "refund");
        Check(Attack == H.UnderAttack && Poll == H.LiquidationPoll && Closed == H.Liquidating, "poll");
        for (const auto& A : Scene.Actors)
        {
            bool Sold{};
            In >> Sold;
            Check(Sold == (A.Selling || std::find(D.Sell.begin(), D.Sell.end(), A.Serial) != D.Sell.end()), "sale");
        }
        if (D.NewOrder >= 0) H.Queues.at(Data.Rules[D.NewOrder].Lane).push_back({D.NewOrder});
        In >> Jobs;
        for (int L = 0; L < int(H.Queues.size()); ++L)
            for (const auto& J : H.Queues[L])
            {
                std::string Id;
                int Lane{}, Paid{};
                In >> Lane >> Id >> Paid;
                Check(--Jobs >= 0 && L == Lane && Data.Rules[J.Type].Id == Id && J.Paid == Paid, "order");
            }
        Check(!Jobs, "remaining orders");
        std::string Extra;
        if (In >> Extra) throw std::runtime_error("recovery extra data " + Name);
        if (Mode == 'L') ++Closing;
        else ++Rescue;
        Active += int(D.Active);
    }
    if (Rescue != 50 || Closing != 39) throw std::runtime_error("recovery coverage");
    std::printf("recovery: %d rescue + %d liquidation Web cases, %d active, orders/refunds/sales/polls matched\n",
                Rescue, Closing, Active);
}
} // namespace Maho::Skirmish
