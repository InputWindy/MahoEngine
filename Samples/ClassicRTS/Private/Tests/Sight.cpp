#include "Gameplay/Session.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace Maho::Skirmish
{
void VerifySight(const FCatalog& Data, const std::filesystem::path& Content)
{
    std::ifstream File(Content / "sight.tsv");
    if (!File) throw std::runtime_error("missing sight.tsv");
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature {
            Name="Observer", Order=10, Before={"Battle"},
            OnFixedTick=function(ctx) end
        }
    )lua";
    FCatalog Land = Data;
    constexpr std::array RankUnits{"PLA", "LTNK", "YURI"};
    constexpr int GroundChecks = 3, Ranks = 3;
    constexpr int PerMap = 1 + GroundChecks + Ranks * int(RankUnits.size());
    int Maps{}, Checks{}, Tiles{};
    std::string Line;
    std::vector<unsigned char> Seen;
    while (std::getline(File, Line))
    {
        std::istringstream Row(Line);
        std::string Tag, Code;
        Row >> Tag >> Code;
        const int Sample = Checks++ % PerMap;
        const auto Check = [&](bool Valid, const std::string& Message) {
            if (!Valid) throw std::runtime_error("sight " + Code + " sample " + std::to_string(Checks) + " " + Message);
        };
        Check(Tag == (Sample == 0 ? "opening" : Sample <= GroundChecks ? "ground" : "rank"),
              "missing or out-of-order sample");
        if (Sample == 0)
        {
            int Count{};
            Row >> Count;
            Check(Row && Count >= 0 && Count <= 10, "opening unit count");
            Check(Maps < int(Land.Maps.size()) && Land.Maps[Maps].Code == Code, "map order");
            Land.LoadMap(Maps);
            FOptions Options{.Country = 7, .Enemy = 0, .Units = Count, .Crates = false, .Seed = 1, .MapIndex = Maps};
            const FSession Session(Land, Options, Observer);
            Seen = Session.View().Explored;
            ++Maps;
        }
        else
        {
            Check(Maps && Land.Maps[Maps - 1].Code == Code, "wrong map");
            int X{}, Y{}, Height{}, Radius{};
            Row >> X >> Y >> Height;
            const auto* Origin = Land.Cell(X, Y);
            Check(Origin && Origin->H == Height, "origin height");
            if (Tag == "rank")
            {
                std::string Id;
                int Rank{};
                Row >> Id >> Rank >> Radius;
                const int Slot = Sample - GroundChecks - 1;
                Check(Row && Id == RankUnits[Slot / Ranks] && Rank == Slot % Ranks, "rank coverage");
                const auto& Rule = Land.Rule(Id);
                const auto HasSight = [](const auto& List) {
                    return std::find(List.begin(), List.end(), "SIGHT") != List.end();
                };
                const bool Enhanced = (Rank >= 1 && HasSight(Rule.VeteranAbilities)) ||
                                      (Rank >= 2 && HasSight(Rule.EliteAbilities));
                Check(Land.SightRadius(Rule, Enhanced) == Radius, Id + " radius");
            }
            else Row >> Radius;
            Check(Row && Radius >= 0 && Radius <= 10, "sight range");
            Seen.assign(Land.Cells.size(), 0);
            Land.RevealGround(*Origin, Radius, Seen);
        }
        int Count{};
        Row >> Count;
        const int Actual = int(std::count(Seen.begin(), Seen.end(), 1));
        Check(Row && Seen.size() == Land.Cells.size() && Actual == Count,
              "expected " + std::to_string(Count) + " cells, got " + std::to_string(Actual));
        int Previous = -1;
        for (int I = 0; I < Count; ++I)
        {
            int Key{};
            Row >> Key;
            const auto* Cell = Land.Cell(Key % 512, Key / 512);
            Check(Row && Key > Previous && Cell && Seen[Cell - Land.Cells.data()], "tile " + std::to_string(Key));
            Previous = Key;
        }
        Check((Row >> std::ws).eof(), "trailing fields");
        Tiles += Count;
    }
    if (Maps != int(Data.Maps.size()) || Checks != Maps * PerMap) throw std::runtime_error("incomplete sight.tsv");
    std::printf("Sight: %d maps, %d samples, %d revealed cells\n", Maps, Checks, Tiles);
}
} // namespace Maho::Skirmish
