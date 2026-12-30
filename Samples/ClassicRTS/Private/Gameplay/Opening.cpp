#include "Gameplay/Battle.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace Maho::Skirmish
{
namespace
{
constexpr int Directions[8][2] = {{0, -1}, {1, -1}, {1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}};
constexpr float Slots[3][2] = {{.25f, -.25f}, {-.25f, .25f}, {.25f, .25f}};

bool Dry(const FCell* C)
{
    return C && C->Walk && !C->Water;
}

bool HasExit(const FCatalog& Data, const FCell& C)
{
    for (const auto& [DX, DY] : Directions)
        if (const auto* N = Data.Cell(C.X + DX, C.Y + DY); Dry(N) && N->Inside) return true;
    return false;
}

// This test precedes deployment. Only the terrain and neutral footprints
// participate in world.js game(), not the later building adjacency rules.
const FCell& YardSite(const FCatalog& Data, const FRule& Yard, const FCell& Start, const std::set<int>& Blocks)
{
    const auto Fits = [&](const FCell* Center) {
        if (!Dry(Center)) return false;
        const int Left = Center->X - (Yard.Width - 1) / 2, Top = Center->Y - (Yard.Height - 1) / 2;
        for (int I = 0; I < Yard.Width; ++I)
            for (int J = 0; J < Yard.Height; ++J)
            {
                const auto* C = Data.Cell(Left + I, Top + J);
                if (!C || !C->Build || C->H != Center->H || Blocks.contains(Key(C->X, C->Y))) return false;
            }
        return true;
    };
    if (Fits(&Start)) return Start;
    const FCell* Best = &Start;
    int Distance = std::numeric_limits<int>::max();
    // near(around(...)) breaks ties by X, then Y, within the full 25x25 square.
    for (int X = -12; X <= 12; ++X)
        for (int Y = -12; Y <= 12; ++Y)
        {
            const int D = X * X + Y * Y;
            if (D >= Distance) continue;
            const auto* C = Data.Cell(Start.X + X, Start.Y + Y);
            if (Fits(C))
            {
                Best = C;
                Distance = D;
            }
        }
    return *Best;
}
} // namespace

void FBattleFeature::OpenScenario()
{
    // Match the default menu's player color and random, non-conflicting rival.
    // This draw comes before the random starting site, even on two-site maps.
    World.Houses[0].Color = 3;
    const int Rival = Draw(7);
    World.Houses[1].Color = Rival + (Rival >= World.Houses[0].Color);
    std::set<int> Blocks;
    for (const auto& A : World.Actors)
    {
        const auto& R = Type(A);
        const int Left = int(A.X) - (R.Width - 1) / 2, Top = int(A.Y) - (R.Height - 1) / 2;
        for (int I = 0; I < R.Width; ++I)
            for (int J = 0; J < R.Height; ++J)
                if (Data.Cell(Left + I, Top + J)) Blocks.insert(Key(Left + I, Top + J));
    }

    std::vector<const FCell*> Candidates, Selected;
    for (const auto& C : Data.Starts) Candidates.push_back(&C);
    std::set<int> Pool;
    for (int T = 0; T < int(World.Houses.size()); ++T)
    {
        auto& H = World.Houses[T];
        H.Country = T ? Options.Enemy : Options.Country;
        H.Cash = Options.Cash;
        Pool.insert(Index(Side(T).Inf));
        Pool.insert(Index(Side(T).Tank));
        int Best = 0, Score = -1;
        if (Selected.empty()) Best = Draw(int(Candidates.size()));
        else
            for (int I = 0; I < int(Candidates.size()); ++I)
            {
                const auto* C = Candidates[I];
                int Sum = 0;
                for (const auto* Other : Selected) Sum += int(std::hypot(C->X - Other->X, C->Y - Other->Y));
                if (Sum > Score)
                {
                    Score = Sum;
                    Best = I;
                }
            }
        Selected.push_back(Candidates.at(Best));
        Candidates.erase(Candidates.begin() + Best);
    }

    int Sum = 0;
    for (int TypeId : Pool)
    {
        const int Cost = Data.Rules.at(TypeId).Cost;
        if (Cost <= 0) throw std::runtime_error("invalid starting unit cost");
        Sum += Cost;
    }
    const int Budget = int(std::round(double(Sum) / Pool.size())) * Options.Units;
    const auto Jitter = [&](int N) {
        const int D = Draw(2);
        return N + (Draw(100) < 50 ? D : -D);
    };

    for (int T = 0; T < int(World.Houses.size()); ++T)
    {
        auto& H = World.Houses[T];
        const auto& F = Side(T);
        const auto& Start = YardSite(Data, Data.Rule(F.Yard), *Selected[T], Blocks);
        H.StartX = Start.X;
        H.StartY = Start.Y;
        H.Home = Spawn(T, Index(F.Mcv), Start.X, Start.Y);
        std::map<int, int> Occupied;
        for (const auto& A : World.Actors)
            if (!Type(A).Building)
                Occupied[Key(int(std::round(A.X)), int(std::round(A.Y)))] = Type(A).Foot ? 1 : 3;
        const auto Put = [&](int TypeId) {
            const bool Foot = Data.Rules.at(TypeId).Foot;
            for (int Radius = 4; Radius < 32; ++Radius)
            {
                const int First = Draw(8);
                for (int Pass = 0; Pass < 2; ++Pass)
                    for (int I = 0; I < 8; ++I)
                    {
                        const auto& [DX, DY] = Directions[(First + I) % 8];
                        int X = Start.X + Radius * DX, Y = Start.Y + Radius * DY;
                        if (Pass)
                        {
                            // Explicit order matters for the shared scenario stream.
                            X = Jitter(X);
                            Y = Jitter(Y);
                        }
                        const auto* C = Data.Cell(X, Y);
                        if (!Dry(C) || !C->Inside || BareBeach(*C) || Blocks.contains(Key(X, Y))) continue;
                        auto& Used = Occupied[Key(X, Y)];
                        if (Used >= (Foot ? 3 : 1) || !HasExit(Data, *C)) continue;
                        auto& A = Get(Spawn(T, TypeId, X, Y));
                        if (Foot)
                        {
                            A.X += Slots[Used][0];
                            A.Y += Slots[Used][1];
                            ++Used;
                        }
                        else
                        {
                            Used = 3;
                            A.Direction = AtlasHeading(15);
                        }
                        World.Actors.back() = A;
                        return true;
                    }
            }
            return false;
        };
        int Balance = Budget, Failed = 0;
        while (Balance > 0 && Failed < 20)
        {
            const int TypeId = Index(Balance > Budget / 3 ? F.Tank : F.Inf);
            if (Put(TypeId)) Balance -= Data.Rules[TypeId].Cost;
            else ++Failed;
        }
        H.Cash += std::max(0, Balance);
        // world.js game() applies difficulty after crediting any unspent unit budget.
        if (T && Options.Level >= 1 && Options.Level <= 3)
            H.Cash += int(Data.ComputerCashPercent[Options.Level - 1] * .01 * H.Cash);
        Recount(T);
    }
}
} // namespace Maho::Skirmish
