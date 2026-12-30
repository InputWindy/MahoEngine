#include "Gameplay/Session.h"
#include "Tests/Smoke.h"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyCommander(const FCatalog& Data, const std::filesystem::path& Content, const std::string& Script)
{
    std::ifstream Input(Content / "commander.tsv");
    std::set<std::pair<int, int>> Seen;
    int Enemy{}, Level{};
    while (Input >> Enemy >> Level)
    {
        std::string Yard, Power, Next;
        std::array<int, 6> Expected{}, At{};
        Input >> Yard >> Power;
        for (auto& I : Expected) Input >> I;
        if (!(Input >> Next) || Enemy < 0 || Enemy > 8 || Level < 1 || Level > 3 ||
            !Seen.emplace(Enemy, Level).second || Expected.back() > 2000)
            throw std::runtime_error("commander sample");
        const FOptions Opt{.Country = 7, .Enemy = Enemy, .Units = 1, .Level = Level, .Crates = false, .Fast = false};
        FSession Game(Data, Opt, Script);
        const auto& V = Game.View();
        const auto& H = V.Houses[1];
        std::string Second;
        for (int I = 1; I <= Expected.back() + 61 && !At[5]; ++I)
        {
            Game.Step();
            const auto* Home = Actor(V, H.Home);
            if (Home && Data.Rules[Home->Type].Id == Yard)
            {
                if (!At[0]) At[0] = I;
                if (!Home->Build && H.Tech.contains(Yard) && !At[1]) At[1] = I;
            }
            if (!H.Queues[0].empty())
            {
                const auto& Name = Data.Rules[H.Queues[0].front().Type].Id;
                if (Name == Power)
                {
                    if (!At[2]) At[2] = I;
                }
                else
                {
                    Second = Name;
                    At[5] = I;
                }
            }
            for (const auto& A : V.Actors)
                if (A.Team == 1 && Data.Rules[A.Type].Id == Power)
                {
                    if (!At[3]) At[3] = I;
                    if (!A.Build && !At[4]) At[4] = I;
                }
        }
        if (!H.Computer || At != Expected || Second != Next)
        {
            std::ostringstream Error;
            Error << "commander country " << Enemy << " level " << Level << " actual";
            for (auto I : At) Error << " " << I;
            Error << " " << Second << " expected";
            for (auto I : Expected) Error << " " << I;
            throw std::runtime_error(Error.str() + " " + Next);
        }
    }
    FView Player;
    Player.Houses[0].Country = 7;
    Player.Houses[0].Tech.insert("CACNST");
    if (!Input.eof() || Seen.size() != 27 ||
        Available(Data, Player, FOptions{}, 0, int(&Data.Rule("NAPOWR") - Data.Rules.data())))
        throw std::runtime_error("commander coverage or player power override");
    std::puts("commander: 27 Web openings (9 countries x 3 levels), 162 deployment/production frames and second orders matched");
}
} // namespace Maho::Skirmish
