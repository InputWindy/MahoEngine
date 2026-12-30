#include "Tests/Smoke.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyReference(const FCatalog& Data, const std::filesystem::path& Content)
{
    std::ifstream In(Content / "web-checks.tsv");
    if (!In) throw std::runtime_error("missing web-checks.tsv");
    std::unique_ptr<FSession> Run;
    int Tabs = 0, Balances = 0;
    std::string Line;
    while (std::getline(In, Line))
    {
        if (Line.empty()) continue;
        std::istringstream Row(Line);
        std::string Tag;
        int Country{};
        if (!(Row >> Tag >> Country)) throw std::runtime_error("malformed reference: " + Line);
        if (Tag == "tab")
        {
            int Tab{};
            std::string Ids, Expected;
            FOptions Options{.Country = Country};
            if (!(Row >> Options.Super >> Tab >> Ids >> Expected)) throw std::runtime_error("invalid tab row");
            FView View;
            auto& Player = View.Houses[0];
            Player.Country = Country;
            if (Ids != "-")
            {
                std::istringstream Buildings(Ids);
                for (std::string Id; std::getline(Buildings, Id, ',');)
                {
                    const auto& T = Data.Rule(Id);
                    if (T.Helipad) Player.Docks += T.Docks;
                    Player.Tech.insert(Id);
                    for (const auto& [Name, Members] : Data.Groups)
                        if (std::find(Members.begin(), Members.end(), Id) != Members.end()) Player.Tech.insert(Name);
                }
            }
            std::string Actual;
            for (int Index : ProductionList(Data, View, Options, 0, Tab))
            {
                if (!Actual.empty()) Actual += ",";
                Actual += Data.Rules[Index].Id;
            }
            if (Actual.empty()) Actual = "-";
            if (Actual != Expected) throw std::runtime_error("web slots: " + Line + " native=" + Actual);
            ++Tabs;
        }
        else if (Tag == "cash")
        {
            int Frame{}, Step{}, Cash{};
            if (!(Row >> Frame >> Step >> Cash)) throw std::runtime_error("invalid cash row");
            if (Frame == 1)
            {
                Run.reset();
                Run = std::make_unique<FSession>(Data, FOptions{.Country = Country, .Units = 0, .Crates = false},
                    R"lua(Maho.GameplayFeature {Name="Observer",Order=10,Before={"Battle"},OnFixedTick=function(ctx) end})lua");
                Run->Send({EAction::Deploy, 0, Run->View().Houses[0].Home});
                for (int Tick = 0; Tick < 54; ++Tick) Run->Step();
                const auto& Power = Data.Rule(Data.Factions[FactionIndex(Country)].Power);
                Run->Send({EAction::Order, 0, 0, int(&Power - Data.Rules.data())});
            }
            if (!Run) throw std::runtime_error("missing cash fixture");
            Run->Step();
            const auto& H = Run->View().Houses[0];
            if (Run->View().Frame != Frame + 54 || H.Queues[0].empty() || H.Queues[0].front().Step != Step ||
                H.Cash != Cash)
                throw std::runtime_error("web cash: " + Line + " native=" + std::to_string(H.Cash));
            ++Balances;
        }
        else throw std::runtime_error("unknown web reference");
    }
    if (Tabs != 720 || Balances != 3726) throw std::runtime_error("incomplete web reference");
    std::printf("PASS Web reference: 9 countries, %d production lists and %d power plant billing frames.\n", Tabs, Balances);
}
} // namespace Maho::Skirmish
