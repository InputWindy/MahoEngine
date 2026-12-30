#include "Tests/Smoke.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyOpenings(FCatalog& Data, const std::filesystem::path& Content, const std::string& Script)
{
    std::ifstream In(Content / "openings.tsv");
    if (!In) throw std::runtime_error("missing openings.tsv");
    const int Original = Data.LoadedMapIndex;
    std::set<std::string> Cases;
    std::array<std::set<int>, 3> Credits;
    int Units = 0, Crates = 0;
    std::string Line;
    while (std::getline(In, Line))
    {
        std::istringstream Row(Line);
        FOptions O;
        std::string Code;
        int Color{};
        std::array<int, 2> Cash{};
        if (!(Row >> Code >> O.Country >> O.Enemy >> O.Seed >> O.Units >> O.Level >> O.Cash >>
              Cash[0] >> Cash[1] >> Color))
            throw std::runtime_error("invalid opening: " + Line);
        const std::string Name = Code + "/" + std::to_string(O.Country) + "/" + std::to_string(O.Units);
        const auto Check = [&](bool OK, const std::string& Reason) {
            if (!OK) throw std::runtime_error("opening " + Name + " seed " + std::to_string(O.Seed) + " " + Reason);
        };
        Check(O.Country >= 0 && O.Country < 9 && O.Enemy >= 0 && O.Enemy < 9 &&
                  (O.Units == 1 || O.Units == 2 || O.Units == 10) && Cases.insert(Name).second, "invalid case");
        Check(O.Level >= 1 && O.Level <= 3 && O.Cash >= 5000 && O.Cash <= 10000 && O.Cash % 100 == 0,
              "invalid difficulty or credits");
        Credits[O.Level - 1].insert(O.Cash);
        const auto Map = std::find_if(Data.Maps.begin(), Data.Maps.end(), [&](const auto& M) { return M.Code == Code; });
        Check(Map != Data.Maps.end(), "unknown map");
        O.MapIndex = int(Map - Data.Maps.begin());
        Data.LoadMap(O.MapIndex);
        FSession Session(Data, O, Script);
        const auto& V = Session.View();
        Check(V.Frame == 0 && V.Houses[0].Color == 3 && V.Houses[1].Color == Color, "colors");
        for (std::size_t Team = 0; Team < Cash.size(); ++Team)
        {
            const auto& H = V.Houses[Team];
            const auto* Base = Actor(V, H.Home);
            Check(Base && Base->X == H.StartX && Base->Y == H.StartY &&
                      Data.Rules[Base->Type].Id == Data.Factions[FactionIndex(H.Country)].Mcv, "home");
            Check(H.Cash == Cash[Team], "cash team=" + std::to_string(Team) + " level=" + std::to_string(O.Level) +
                      " setup=" + std::to_string(O.Cash) + " web=" + std::to_string(Cash[Team]) +
                      " native=" + std::to_string(H.Cash));
        }
        std::string Expected;
        Check(V.Crates.size() == 2, "crate count");
        for (const auto& [Cell, End] : V.Crates)
        {
            const auto Actual = std::to_string(Cell) + "," + std::to_string(End);
            Row >> Expected;
            Check(Row && Actual == Expected, "crate web=" + Expected + " native=" + Actual);
            ++Crates;
        }
        for (const auto& A : V.Actors)
        {
            if (A.Team < 0) continue;
            std::ostringstream Out;
            Out << A.Team << ',' << Data.Rules[A.Type].Id << ',' << A.X * 4 << ',' << A.Y * 4 << ','
                << A.Serial << ',' << ((A.Direction + 12) & 15);
            Row >> Expected;
            Check(Row && Out.str() == Expected, "unit web=" + Expected + " native=" + Out.str());
            ++Units;
        }
        Check(!(Row >> Expected), "missing unit " + Expected);
    }
    Data.LoadMap(Original);
    if (Cases.size() != Data.Maps.size() * 9 * 3) throw std::runtime_error("incomplete opening reference");
    for (const auto& Values : Credits)
        if (Values.size() != 51) throw std::runtime_error("incomplete difficulty and credits coverage");
    std::printf("PASS Web starts: %zu maps, %zu games, %d units (type, team, serial, cell, facing), "
                "%d crates (cell, expiry), both balances across 3 levels x 51 credits.\n",
                Data.Maps.size(), Cases.size(), Units, Crates);
}
} // namespace Maho::Skirmish
