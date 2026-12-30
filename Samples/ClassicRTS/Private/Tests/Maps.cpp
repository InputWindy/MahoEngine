#include "Gameplay/Session.h"
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyMaps(FCatalog& Data, const std::string& Script)
{
    const int Original = Data.LoadedMapIndex;
    const int Count = int(Data.Maps.size());
    if (Count < 77) throw std::runtime_error("maps: incomplete fixed map catalog");
    std::size_t TotalCells = 0, Sites = 0, Civilians = 0;
    for (int I = 0; I < Count; ++I)
    {
        Data.LoadMap(I);
        const auto& Map = Data.Maps.at(I);
        const auto Check = [&](bool Valid, const std::string& Reason) {
            if (!Valid) throw std::runtime_error("maps: " + Map.Code + " " + Reason);
        };
        Check(Data.LoadedMapIndex == I && int(Data.Starts.size()) == Map.Capacity, "launch points");
        Check(Data.Bounds.Width == Map.Width && Data.Bounds.Height == Map.Height, "playable rectangle");
        if (Map.Code == "MP12S4")
        {
            const auto* Coast = Data.Cell(103, 144);
            const auto& Tank = Data.Rule("MTNK");
            Check(Coast && Coast->Walk && BareBeach(*Coast) && !Traversable(Tank, Coast) &&
                      Traversable(Tank, Data.Cell(103, 148)) && Traversable(Data.Rule("SHAD"), Coast),
                  "shore is not a ground spawn or movement cell");
            auto Deck = *Coast;
            Deck.Bridge = true;
            Check(!BareBeach(Deck) && Traversable(Tank, &Deck), "deck over beach");
        }
        // These cells attracted starting crates before the static crossing
        // overlays in the local web project were applied to the grid.
        if (Map.Code == "MP20T6")
        {
            const auto* Deck = Data.Cell(81, 96);
            Check(Deck && Deck->Land == 9 && Deck->Bridge && Deck->Walk && !Deck->Water && !Deck->Build &&
                      !Deck->OreFloor,
                  "low road over water");
        }
        if (Map.Code == "MP33U4")
        {
            const auto* Fence = Data.Cell(46, 61);
            Check(Fence && !Fence->Build && !Fence->OreFloor && !Fence->Water,
                  "fence excludes building, ore and crate sites");
        }
        Check(Data.Rule("GAYARD").Disabled == Map.DisableYards &&
                  Data.Rule("NAYARD").Disabled == Map.DisableYards,
              "shipyard availability, expected " + std::to_string(Map.DisableYards) + ", found " +
              std::to_string(Data.Rule("GAYARD").Disabled) + "/" + std::to_string(Data.Rule("NAYARD").Disabled));
        for (const auto& Start : Data.Starts)
        {
            const auto* Cell = Data.Ground(Start.Px, Start.Py);
            Check(Cell && Cell->Px == Start.Px && Cell->Py == Start.Py && Cell->Inside, "spawn projection");
        }
        TotalCells += Data.Cells.size();
        {
            const auto Pixels = Data.ReadTerrain(I);
            Check(Pixels.size() == (I ? std::size_t(Map.Width) * Map.Height * 4 : 0), "decoded terrain size");
            if (I) Check(Pixels[3] == 255 && Pixels.back() == 255, "terrain clipping");
        }
        FOptions Options;
        Options.MapIndex = I;
        Options.Crates = false;
        Options.Units = 0;
        Options.Country = I % 3 == 0 ? 7 : I % 3 == 1 ? 0 : 6;
        const auto& Side = Data.Factions[FactionIndex(Options.Country)];
        FSession Match(Data, Options, Script);
        const auto& View = Match.View();
        Check(View.Explored.size() == Data.Cells.size(), "initial terrain visibility");
        std::size_t Next = 0;
        const auto CheckSite = [&](const FSite& Site, bool Civilian) {
            const auto& A = View.Actors.at(Next++);
            const auto& R = Data.Rules[A.Type];
            const int HP = std::max(1, (R.Strength * Site.Condition + (Civilian ? 128 : 0)) / 256);
            Check(A.Team == -1 && R.Id == Site.Id && A.X == Site.X && A.Y == Site.Y && A.HP == HP &&
                      A.CivicImage == Site.CivicImage, "neutral building " + Site.Id);
        };
        for (const auto& Site : Data.Sites) CheckSite(Site, false);
        for (const auto& Site : Data.CivicSites) CheckSite(Site, true);
        Sites += Data.Sites.size();
        Civilians += Data.CivicSites.size();
        const auto Base = std::find_if(View.Actors.begin(), View.Actors.end(), [&](const FActor& A) {
            return A.Team == 0 && Data.Rules[A.Type].Id == Side.Mcv;
        });
        Check(Base != View.Actors.end(), "missing construction vehicle");
        Match.Send({EAction::Deploy, 0, Base->Serial});
        for (int Step = 0; Step < 54; ++Step) Match.Step();
        const int Power = int(&Data.Rule(Side.Power) - Data.Rules.data());
        Check(Available(Data, View, Options, 0, Power), "deployment");
        Match.Send({EAction::Order, 0, 0, Power});
        Match.Step();
        const auto& Queue = View.Houses[0].Queues[0];
        Check(!Queue.empty() && Queue.front().Type == Power, "power plant production");
    }
    Data.LoadMap(Original);
    std::printf("PASS neutral placements: %zu fixed sites, %zu civilian buildings, type, position, HP and image.\n",
                Sites, Civilians);
    std::printf("PASS Maps: %d maps, %zu cells, terrain decode, spawn, deployment and power orders.\n",
                Count, TotalCells);
}
} // namespace Maho::Skirmish
