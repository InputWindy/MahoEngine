#include "Model/Match.h"

#include <cstdio>
#include <fstream>
#include <set>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyPlots(const FCatalog& Data, const std::filesystem::path& Content)
{
    const auto Type = [&](std::string_view Id) { return int(&Data.Rule(Id) - Data.Rules.data()); };
    std::ifstream Input(Content / "plot.tsv");
    std::string Scene, Tag, Where;
    const auto Check = [&](bool Ok, const std::string& What) {
        if (!Ok) throw std::runtime_error("plot " + Scene + " " + Where + " " + What);
    };
    const auto Read = [&](auto&... Values) {
        Check(bool((Input >> ... >> Values)), "truncated plot.tsv");
    };
    const auto Expect = [&](std::string_view Expected) {
        Read(Tag);
        Check(Tag == Expected, "expected " + std::string(Expected) + ", got " + Tag);
    };
    Check(Input.is_open(), "missing plot.tsv");
    int Scenes = 0, Queries = 0, Tiles = 0, Valid = 0, Mixed = 0, Spans = 0;
    std::set<std::string> FirstReasons;
    while (Input >> Tag)
    {
        Check(Tag == "scene", "unexpected record " + Tag);
        ++Scenes;
        Where.clear();
        int Units, Crates, Cleared, Plots;
        Read(Scene, Units, Crates, Cleared, Plots);
        FView V;
        for (const auto& C : Data.Cells)
            if (C.Ore) V.Minerals[Key(C.X, C.Y)] = C.Ore;
        for (int I = 1; I <= Units; ++I)
        {
            Expect("unit");
            FActor A{};
            std::string Id;
            int X4, Y4;
            Read(Id, A.Team, X4, Y4, A.HP, A.Build, A.Selling, A.Riding, A.Rally);
            A.Serial = I;
            A.Type = Type(Id);
            A.X = X4 * .25f;
            A.Y = Y4 * .25f;
            V.Actors.push_back(A);
        }
        for (int I = 0; I < Crates + Cleared; ++I)
        {
            Expect(I < Crates ? "crate" : "clear");
            int X, Y;
            Read(X, Y);
            if (I < Crates) V.Crates[Key(X, Y)] = 90;
            else Check(V.Minerals.erase(Key(X, Y)) == 1, "missing ore deposit");
        }
        for (int I = 0; I < Plots; ++I)
        {
            Expect("plot");
            std::string Id, First;
            int Team, X, Y, Ignore, Count;
            bool Legal;
            Read(Id, Team, X, Y, Ignore, Legal, First, Count);
            Where = Id + " at " + std::to_string(X) + "," + std::to_string(Y);
            const int Index = Type(Id);
            const auto Preview = InspectPlot(Data, V, Team, Index, X, Y, Ignore);
            Check(int(Preview.size()) == Count, "preview length " + std::to_string(Preview.size()) +
                                                ", expected " + std::to_string(Count));
            Check(CanPlace(Data, V, Team, Index, X, Y, Ignore) == Legal, "placement decision");
            ++Queries;
            if (Legal) ++Valid;

            int Green = 0;
            std::string_view Failure;
            for (const auto& Tile : Preview)
            {
                Expect("tile");
                std::string Reason;
                int TX, TY;
                Read(TX, TY, Reason);
                const auto* Expected = TX == -1 && TY == -1 ? nullptr : Data.Cell(TX, TY);
                const auto Position = "tile " + std::to_string(TX) + "," + std::to_string(TY);
                Check(Tile.Cell == Expected && (Expected || TX == -1), Position + " order");
                if (Reason == "-") Reason.clear();
                Check(Tile.Reason == Reason, Position + " expected [" + Reason + "] got [" +
                                             std::string(Tile.Reason) + "]");
                if (Tile.Reason.empty()) ++Green;
                else if (Failure.empty()) Failure = Tile.Reason;
                ++Tiles;
            }
            if (First == "-") First.clear();
            Check(First == Failure, "first invalid cell");
            if (!First.empty()) FirstReasons.insert(First);
            Check(Legal == (Count > 0 && Green == Count), "preview disagrees with placement");
            if (Green && Green < Count) ++Mixed;

            // WallSpan returns only the gaps filled in after the purchased tile.
            if (Data.Rules[Index].Wall)
            {
                const auto Span = WallSpan(Data, V, Team, Index, X, Y);
                Check(int(Span.size()) == (Legal ? Count - 1 : 0), "wall length");
                for (std::size_t J = 0; J < Span.size(); ++J)
                    Check(Span[J] == Preview[J + 1].Cell, "wall order");
                Spans += int(Span.size());
            }
        }
    }
    Check(Scenes == 22 && Queries == 74 && Tiles == 582 && Valid == 32 && Mixed == 22 && Spans == 39 &&
          FirstReasons.size() == 10, "coverage");
    std::printf("PASS placement: %d Web scenes, %d plots, %d cells, %d mixed, %d wall links, %zu reasons.\n",
                Scenes, Queries, Tiles, Mixed, Spans, FirstReasons.size());
}
} // namespace Maho::Skirmish
