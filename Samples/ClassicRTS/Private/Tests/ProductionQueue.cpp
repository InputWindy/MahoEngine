#include "Gameplay/Session.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>

namespace Maho::Skirmish
{
namespace
{
std::string DescribeLine(const FCatalog& Data, const std::deque<FJob>& Jobs)
{
    if (Jobs.empty()) return "-";
    const auto& Head = Jobs.front();
    std::ostringstream Out;
    Out << Data.Rules.at(Head.Type).Id << ':' << Head.Step << ':' << Head.Paid << ':' << Head.Left
        << ':' << Head.Period << ':' << Head.Sequence << ':' << Head.Paused << ':' << Head.Short;
    for (std::size_t I = 1; I < Jobs.size(); ++I)
    {
        const auto& J = Jobs[I];
        if (J.Step || J.Paid || J.Left || J.Period || J.Sequence || J.Paused || J.Short)
            throw std::runtime_error("waiting product has active production state");
        Out << ',' << Data.Rules.at(J.Type).Id;
    }
    return Out.str();
}
} // namespace

void VerifyProductionQueue(const FCatalog& Data, const std::filesystem::path& Content)
{
    std::ifstream File(Content / "queues.tsv");
    if (!File) throw std::runtime_error("missing queues.tsv");
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature {
            Name="Observer", Order=10, Before={"Battle"},
            OnFixedTick=function(ctx) end
        }
    )lua";
    FCatalog Land = Data;
    Land.LoadMap(0);
    std::unique_ptr<FSession> Game;
    std::string Line, Name;
    std::set<std::string> Cases;
    int Checks{}, Gestures{}, Ticks{};
    const auto Type = [&](const std::string& Id) { return int(&Land.Rule(Id) - Land.Rules.data()); };
    const auto Check = [&](bool Valid, const std::string& What) {
        if (!Valid) throw std::runtime_error("production " + Name + " " + What + " [" + Line + "]");
    };
    while (std::getline(File, Line))
    {
        std::istringstream Row(Line);
        std::string Tag, Id, Extra;
        Row >> Tag;
        if (Tag == "deploy")
        {
            int Cash{};
            Check((Row >> Name >> Cash) && Cash > 0 && Cases.insert(Name).second, "invalid fixture");
            Game.reset();
            const FOptions Options{.Country = 7, .Enemy = 0, .Cash = Cash, .Units = 0, .Crates = false, .Seed = 1};
            Game = std::make_unique<FSession>(Land, Options, Observer);
            Game->Send({EAction::Deploy, 0, Game->View().Houses[0].Home});
        }
        else if (Tag == "click")
        {
            int Quantity{};
            Check(Game && (Row >> Id >> Quantity) &&
                      (Quantity == -5 || Quantity == -1 || Quantity == 1 || Quantity == 5),
                  "invalid gesture");
            FCommand Command{Quantity > 0 ? EAction::Order : EAction::Hold, 0, 0, Type(Id)};
            Command.Quantity = Quantity > 0 ? Quantity : -Quantity;
            Game->Send(Command);
            ++Gestures;
        }
        else if (Tag == "place")
        {
            int X{}, Y{};
            Check(Game && (Row >> Id >> X >> Y) && Land.Cell(X, Y), "invalid placement");
            Game->Send({EAction::Place, 0, 0, Type(Id), X, Y});
        }
        else if (Tag == "sell")
        {
            Check(Game && (Row >> Id), "invalid sale");
            const auto& Units = Game->View().Actors;
            const int Building = Type(Id);
            const auto It = std::find_if(Units.begin(), Units.end(), [&](const FActor& A) {
                return A.Team == 0 && A.Type == Building && !A.Build && !A.Selling;
            });
            Check(It != Units.end(), "missing producer");
            Game->Send({EAction::Sell, 0, It->Serial});
        }
        else if (Tag == "check")
        {
            int Frame{}, Cash{}, Capacity{}, Drain{}, Sequence{};
            std::string Output;
            Check(Game && (Row >> Frame >> Cash >> Capacity >> Drain >> Sequence >> Output) &&
                      Frame > Game->View().Frame && Frame <= 5000, "invalid checkpoint");
            const auto& V = Game->View();
            while (V.Frame < Frame && V.Winner < 0)
            {
                Game->Step();
                ++Ticks;
            }
            const auto& H = V.Houses[0];
            Check(V.Frame == Frame && V.Winner < 0, "unexpected match end");
            Check(H.Cash == Cash, "native cash=" + std::to_string(H.Cash));
            Check(H.Capacity == Capacity && H.Drain == Drain, "native power=" + std::to_string(H.Capacity) +
                      "/" + std::to_string(H.Drain));
            Check(H.FactorySequence == Sequence, "native sequence=" + std::to_string(H.FactorySequence));
            std::string Delivered;
            for (const auto& A : V.Actors)
                if (A.Team == 0 && Land.Rules.at(A.Type).Foot)
                {
                    if (!Delivered.empty()) Delivered += ',';
                    Delivered += Land.Rules[A.Type].Id;
                }
            if (Delivered.empty()) Delivered = "-";
            Check(Delivered == Output, "native deliveries=" + Delivered);
            for (const auto& Queue : H.Queues)
            {
                std::string Expected;
                const auto Actual = DescribeLine(Land, Queue);
                Check((Row >> Expected) && Actual == Expected, "native queue=" + Actual);
            }
            ++Checks;
        }
        else Check(false, "invalid reference command");
        Check(!(Row >> Extra), "extra fields");
    }
    Check(File.eof() && Cases.size() == 4 && Checks == 70 && Gestures == 64 && Ticks == 4473,
          "incomplete queue reference");
    std::printf("PASS Web production: %zu cases, %d gestures, %d ticks, %d queue and cash snapshots.\n",
                Cases.size(), Gestures, Ticks, Checks);
}
} // namespace Maho::Skirmish
