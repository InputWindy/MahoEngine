#pragma once
#include "Model/Match.h"
#include <algorithm>
#include <cmath>

namespace Maho::Skirmish
{
inline void MarkFoundations(const FCatalog& Data, const FView& View, std::vector<unsigned char>& Blocked)
{
    Blocked.assign(Data.Cells.size(), 0);
    for (const auto& B : View.Actors)
    {
        const auto& T = Data.Rules[B.Type];
        if (B.HP <= 0 || !T.Building) continue;
        const int X = int(std::round(B.X)) - (T.Width - 1) / 2;
        const int Y = int(std::round(B.Y)) - (T.Height - 1) / 2;
        for (int I = X; I < X + T.Width; ++I)
            for (int J = Y; J < Y + T.Height; ++J)
                if (const auto* C = Data.Cell(I, J)) Blocked[C - Data.Cells.data()] = 1;
    }
}

// One allocation per destination, not per arrival tick. Stable ties follow
// the Web map's x-then-y iteration. A failed allocation keeps the requested cell.
class FFormation
{
    const FCatalog& Data;
    const std::vector<unsigned char>& Blocked;
    std::vector<const FCell*> Choices;
  public:
    FFormation(const FCatalog& Catalog, const std::vector<unsigned char>& Occupied, int X, int Y, std::size_t Count)
        : Data(Catalog), Blocked(Occupied)
    {
        const int Radius = int(std::ceil(std::sqrt(Count))) + 3;
        for (int U = X - Radius; U <= X + Radius; ++U)
            for (int V = Y - Radius; V <= Y + Radius; ++V)
                if (const auto* C = Data.Cell(U, V); C && C->Inside) Choices.push_back(C);
        const auto Score = [&](const FCell* C) {
            const int DX = C->X - X, DY = C->Y - Y;
            return DX * DX + DY * DY;
        };
        std::stable_sort(Choices.begin(), Choices.end(), [&](auto* A, auto* B) { return Score(A) < Score(B); });
    }
    void Assign(const FRule& R, int& X, int& Y)
    {
        const auto It = std::find_if(Choices.begin(), Choices.end(), [&](const FCell* C) {
            if (R.Air) return true;
            if (Blocked[C - Data.Cells.data()]) return false;
            return R.Amphibious ? C->Walk || C->Water : R.Boat ? C->Water : C->Walk;
        });
        if (It == Choices.end()) return;
        X = (*It)->X;
        Y = (*It)->Y;
        Choices.erase(It);
    }
};
} // namespace Maho::Skirmish
