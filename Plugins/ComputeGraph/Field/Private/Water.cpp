// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeField/Water.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace Maho::ComputeField
{
FField MakeField(std::uint32_t Width, std::uint32_t Height)
{
    const auto Count = std::uint64_t{Width} * Height;
    if (!Count || Count > MaxCells) return {};
    return {Width, Height, 0, std::vector<FCell>(static_cast<std::size_t>(Count))};
}

bool IsValid(const FField& Field) noexcept
{
    return !Field.Cells.empty() && Field.Cells.size() <= MaxCells
        && Field.Cells.size() == std::uint64_t{Field.Width} * Field.Height
        && std::ranges::all_of(Field.Cells, [](const FCell& C) {
            return std::isfinite(C.Height) && std::isfinite(C.Velocity);
        });
}

bool IsValid(const FImpulse& Impulse, const FField& Field) noexcept
{
    return Impulse.Step && Impulse.X < Field.Width && Impulse.Y < Field.Height
        && std::isfinite(Impulse.Strength);
}

bool Advance(const FField& Previous, std::span<const FImpulse> Impulses, FField& Next)
{
    if (&Next == &Previous || Previous.Step == UINT32_MAX || !IsValid(Previous)) return false;
    const auto W = Previous.Width, H = Previous.Height;
    auto Candidate = MakeField(W, H);
    Candidate.Step = Previous.Step + 1;
    const auto& A = Previous.Cells;
    for (std::uint32_t Y = 0; Y < H; ++Y)
    for (std::uint32_t X = 0; X < W; ++X)
    {
        // Clamp missing neighbours to the edge. Read the same previous
        // snapshot at every point, including corners and single-cell axes.
        const auto I = Y * W + X;
        const float Horizontal = A[X ? I-1 : I].Height + A[X+1 < W ? I+1 : I].Height;
        const float Vertical = A[Y ? I-W : I].Height + A[Y+1 < H ? I+W : I].Height;
        const float Laplacian = (Horizontal + Vertical) - 4.f * A[I].Height;
        Candidate.Cells[I].Velocity = (A[I].Velocity + Laplacian * .125f) * .96875f;
    }
    for (const auto& E : Impulses)
    {
        if (!IsValid(E, Previous)) return false;
        if (E.Step == Candidate.Step) Candidate.Cells[E.Y * W + E.X].Velocity += E.Strength;
    }
    for (std::size_t I = 0; I < A.size(); ++I)
    {
        auto& C = Candidate.Cells[I];
        C.Height = A[I].Height + C.Velocity;
        if (!std::isfinite(C.Height) || !std::isfinite(C.Velocity)) return false;
    }
    Next = std::move(Candidate);
    return true;
}
}
