#include "Model/Catalog.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace Maho::Skirmish
{
int FCatalog::SightKey(const FCell& Cell) noexcept
{
    // intelligence.js sightOffset uses a different projection from the
    // cursor's pixel-to-ground transform, including a correction at z=728.
    static const double Scale = 60.0 / std::hypot(256., 256.) * .865897536277771;
    const int Z = Cell.H * 104;
    const int Shift = int(std::round(Z * Scale + (Z >= 728))) / 30;
    return (Cell.Y - Shift) * 512 + Cell.X - Shift;
}

int FCatalog::SightRadius(const FRule& Rule, bool Enhanced) const noexcept
{
    return std::clamp(int(std::round(Rule.Sight * (Enhanced ? double(VeteranSight) : 1.))), 0, 10);
}

void FCatalog::RevealGround(const FCell& Origin, int Radius, std::vector<unsigned char>& Explored) const
{
    if (Radius <= 0) return;
    if (Explored.size() != Cells.size()) throw std::invalid_argument("sight grid size");
    const int R = std::min(Radius, 10);
    const int Base = SightKey(Origin);
    // For a fixed y the Web ring covers a contiguous row. Its distance
    // metric is max(dx,dy) + floor(min(dx,dy)/2), using absolute deltas.
    const auto& Index = *SightIndex;
    for (int Y = -R; Y <= R; ++Y)
    {
        const int DY = std::abs(Y);
        int Half = R;
        while (std::max(Half, DY) + std::min(Half, DY) / 2 > R) --Half;
        const int Center = Base + Y * 512;
        auto It = std::lower_bound(Index.begin(), Index.end(), Center - Half,
                                   [](const auto& Entry, int Key) { return Entry.first < Key; });
        for (; It != Index.end() && It->first <= Center + Half; ++It)
            Explored[It->second] = 1;
    }
}
} // namespace Maho::Skirmish
