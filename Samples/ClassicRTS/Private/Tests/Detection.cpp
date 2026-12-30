#include "Model/Match.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyDetection(const FCatalog& Data, const std::filesystem::path& Content)
{
    // The detection fixture records the reference results independently of
    // movement and map generation. Each first actor is the subject under test.
    std::ifstream Input(Content / "detection.tsv");
    if (!Input) throw std::runtime_error("missing detection.tsv");
    FCatalog Golden = Data;
    Golden.LoadMap(0);
    std::set<std::string> Names;
    std::string Name, Token;
    const auto Check = [&](bool OK, const std::string& What) {
        if (!OK) throw std::runtime_error("detection " + Name + ": " + What);
    };
    const auto Type = [&](const std::string& Id) { return int(&Golden.Rule(Id) - Golden.Rules.data()); };
    constexpr std::array Fields{"concealment", "detected/player", "detected/rival", "gap/player", "gap/rival",
                                "terrain", "target", "display", "radar"};
    while (Input >> Token)
    {
        FView V;
        bool Explored{};
        int Outage{}, Count{};
        Check(Token == "case" && (Input >> Name >> V.Frame >> Explored >> V.Revealed >> Outage >> Count) &&
                  Names.insert(Name).second && Count > 0 && Count <= 8 && Outage >= -1 && Outage <= 1,
              "invalid snapshot");
        if (Outage >= 0) V.Houses[Outage].OutageUntil = V.Frame + 1;
        for (int I = 0; I < Count; ++I)
        {
            auto& A = V.Actors.emplace_back();
            std::string Id, Disguise;
            bool Gap{};
            Check((Input >> Token >> A.Serial >> Id >> A.Team >> A.X >> A.Y >> A.HP >> A.Build >> A.Selling >>
                   A.Moving >> A.StillSince >> A.ExposedUntil >> A.FlashUntil >> Disguise >> A.DisguiseTeam >>
                   A.Experience >> A.Riding >> Gap) && Token == "actor",
                  "invalid actor");
            A.Type = Type(Id);
            if (Disguise != "-") A.DisguiseType = Type(Disguise);
            if (Gap) V.Gaps.push_back(A.Serial);
        }
        const auto& A = V.Actors.front();
        if (Explored)
        {
            const auto* Cell = Golden.Cell(int(std::round(A.X)), int(std::round(A.Y)));
            Check(Cell != nullptr, "target cell");
            V.Explored.resize(Golden.Cells.size());
            V.Explored.at(Cell - Golden.Cells.data()) = 1;
        }
        Check((Input >> Token) && Token == "result", "missing reference results");
        const std::array<int, Fields.size()> Actual{
            V.Concealed(Golden, A),       V.Detected(Golden, A, 0), V.Detected(Golden, A, 1),
            V.Obscured(Golden, A, 0),     V.Obscured(Golden, A, 1), V.VisibleTerrain(Golden, A),
            V.Visible(Golden, A),         V.DisplayActor(Golden, A), V.RadarTeam(Golden, A)};
        for (std::size_t I = 0; I < Actual.size(); ++I)
        {
            int Expected{};
            Check(bool(Input >> Expected), "truncated reference results");
            Check(Actual[I] == Expected, std::string(Fields[I]) + " expected " + std::to_string(Expected) +
                                             " got " + std::to_string(Actual[I]));
        }
    }
    Check(Input.eof() && Names.size() == 59, "incomplete reference set");
    std::printf("PASS detection: %zu Web snapshots, %zu cloak, sensor, gap, display, targeting and radar checks.\n",
                Names.size(), Names.size() * Fields.size());
}
} // namespace Maho::Skirmish
