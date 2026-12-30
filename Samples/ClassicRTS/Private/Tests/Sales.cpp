#include "Gameplay/Session.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifySales(const FCatalog& Data, const std::filesystem::path& Content)
{
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature{Name="Observer",Order=10,Before={"Battle"},OnFixedTick=function(ctx) end}
    )lua";
    std::ifstream Input(Content / "sales.tsv");
    int Country, Enemy, X, Y, Duration, CrewAt, SoldAt, Before, After, Count;
    std::string Yard;
    unsigned Seed;
    int Cases = 0, People = 0, Engineers = 0;
    while (Input >> Country >> Enemy >> Seed >> Yard >> X >> Y >> Duration >> CrewAt >> SoldAt >> Before >> After >> Count)
    {
        const auto Check = [&](bool Ok, const std::string& What) {
            if (!Ok) throw std::runtime_error("sale " + Yard + " seed " + std::to_string(Seed) + " " + What);
        };
        FSession Game(Data, {.Country = Country, .Enemy = Enemy, .Cash = Before, .Units = 0,
                             .Crates = false, .Seed = Seed, .Fast = false}, Observer);
        const auto& V = Game.View();
        const auto& House = V.Houses[0];
        const int Home = House.Home;
        const auto Crew = [&] {
            std::vector<FActor> List;
            for (const auto& A : V.Actors)
                if (!A.Team && A.Serial != Home) List.push_back(A);
            return List;
        };
        Game.Send({EAction::Deploy, 0, Home});
        for (int I = 0; I < 31; ++I) Game.Step();
        const auto* Site = Actor(V, Home);
        Check(Site && Site->X == X && Site->Y == Y && Data.Rules[Site->Type].Id == Yard && !Site->Build,
              "incorrect yard");
        Check(Data.Rule(Yard).SaleDuration == Duration && House.Cash == Before && Crew().empty(), "initial state");
        Game.Send({EAction::Sell, 0, Home});
        int Roll = 0;
        for (int I = 32; I <= SoldAt; ++I)
        {
            Game.Step();
            const auto Spawned = Crew();
            Check(int(Spawned.size()) == (I < CrewAt ? 0 : Count), "crew timing " + std::to_string(I));
            Check(House.Cash == (I < SoldAt ? Before : After), "refund timing " + std::to_string(I));
            Check((Actor(V, Home) != nullptr) == (I < SoldAt), "building removal timing");
            if (I != CrewAt) continue;
            for (const auto& A : Spawned)
            {
                std::string Id;
                int U, W;
                Check(bool(Input >> Id >> U >> W), "incomplete reference");
                const auto& R = Data.Rules[A.Type];
                Check(Id == R.Id && U == A.X && W == A.Y, "expected " + Id + " " + std::to_string(U) + "," +
                      std::to_string(W) + " got " + R.Id + " " + std::to_string(int(A.X)) + "," +
                      std::to_string(int(A.Y)));
                if (R.Id == Data.Engineer) ++Roll;
                ++People;
            }
        }
        Check(Roll <= 1, "multiple engineers");
        Engineers += Roll;
        ++Cases;
    }
    if (!Input.eof() || Cases != 30 || People != 130 || Engineers != 20)
        throw std::runtime_error("incomplete Web sale reference");
    std::printf("PASS sales: %d Web games, %d survivors including %d engineers, crew on step 2, refund on step 25.\n",
                Cases, People, Engineers);
}
} // namespace Maho::Skirmish
