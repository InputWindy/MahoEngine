#include "Gameplay/Battle.h"
#include "Gameplay/Formation.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace Maho::Skirmish
{
void FBattleFeature::EvacuateCrew(const FActor& Source, int Value)
{
    const auto& R = Type(Source);
    const bool Allied = FactionIndex(World.Houses[Source.Team].Country) == 1;
    const int Divisor = Allied ? Data.AlliedSurvivorDivisor : Data.SovietSurvivorDivisor;
    if (Divisor <= 0 || !R.Crewed) return;
    const int Count = std::clamp(Value / Divisor, 1, 5);
    const int Default = Index(Allied ? Data.AlliedCrew : Data.SovietCrew);
    const int Engineer = Index(Data.Engineer);
    const int Left = int(Source.X) - (R.Width - 1) / 2;
    const int Top = int(Source.Y) - (R.Height - 1) / 2;
    const bool Yard = R.Id.ends_with("CNST");
    bool HasEngineer = false;

    // orders.js free() prefers the nearest reachable tile. Occupied cells
    // carry a penalty, allowing infantry to stack only as a last resort.
    MarkFoundations(Data, World, Blocked);
    std::set<int> Taken;
    for (const auto& A : World.Actors)
        if (A.HP > 0 && !Type(A).Building && !A.Riding)
            Taken.insert(Key(int(std::round(A.X)), int(std::round(A.Y))));
    const auto Solid = [&](const FCell* C) {
        return C && Blocked[std::size_t(C - Data.Cells.data())];
    };
    const auto CanStand = [&](const FCell* C) { return C && C->Inside && C->Walk && !Solid(C); };
    const auto HasExit = [&](const FCell& C) {
        for (int X = C.X - 1; X <= C.X + 1; ++X)
            for (int Y = C.Y - 1; Y <= C.Y + 1; ++Y)
            {
                if (C.X == X && C.Y == Y) continue;
                const auto* Next = Data.Cell(X, Y);
                if (!CanStand(Next) || std::abs(C.H - Next->H) > 1) continue;
                if (X != C.X && Y != C.Y && Solid(Data.Cell(C.X, Y)) && Solid(Data.Cell(X, C.Y))) continue;
                return true;
            }
        return false;
    };

    for (int N = 0; N < Count; ++N)
    {
        // Consume the shared scenario stream even for ordinary buildings.
        // A second engineer is rerolled, not silently changed to infantry.
        int TypeId;
        do
        {
            const int Roll = Draw(100);
            TypeId = Yard && Roll < 25 ? Engineer : Default;
        } while (HasEngineer && TypeId == Engineer);
        HasEngineer |= TypeId == Engineer;
        const int Tile = Draw(R.Width * R.Height);
        const int OriginX = Left + Tile / R.Height, OriginY = Top + Tile % R.Height;
        const FCell* Best = nullptr;
        double Score = std::numeric_limits<double>::infinity();
        for (int X = OriginX - 4; X <= OriginX + 4; ++X)
            for (int Y = OriginY - 4; Y <= OriginY + 4; ++Y)
            {
                const auto* C = Data.Cell(X, Y);
                if (!CanStand(C) || !HasExit(*C)) continue;
                const double Distance = std::hypot(X - OriginX, Y - OriginY) + (Taken.contains(Key(X, Y)) ? 8 : 0);
                if (Distance >= Score) continue;
                Best = C;
                Score = Distance;
            }
        if (!Best || TypeId < 0) continue;
        Spawn(Source.Team, TypeId, Best->X, Best->Y);
        Taken.emplace(Key(Best->X, Best->Y));
    }
}
} // namespace Maho::Skirmish
