// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeDunes/Dunes.h>
#include <ComputeField/SamplingGrid.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace Maho::ComputeDunes
{
namespace
{
bool Unit(float Value) { return Value >= 0.f && Value <= 1.f; }
bool ValidCell(FCell Cell) { return Unit(Cell.Height) && Unit(Cell.Wetness); }
std::uint32_t Distance(std::uint32_t A, std::uint32_t B) { return A < B ? B - A : A - B; }
}

bool Valid(FRecipe Recipe) noexcept
{
    return Recipe.Crest < Side && Recipe.WetPercent <= 100;
}

bool Valid(const FField& Field) noexcept
{
    return std::ranges::all_of(Field.Cells, ValidCell);
}

bool Valid(const FForcing& Input) noexcept
{
    return Unit(std::abs(Input.Wind)) && Unit(Input.Rain) && Input.Prints.size() <= MaxPrints
        && std::ranges::all_of(Input.Prints, [](const FPrint& P)
        {
            return P.X < Side && P.Y < Side && P.Depth > 0.f && P.Depth <= .5f;
        });
}

FField Generate(FRecipe Recipe)
{
    if (!Valid(Recipe)) throw std::invalid_argument("Invalid dune recipe");
    FField Initial;
    for (std::uint32_t Y = 0; Y < Side; ++Y)
    for (std::uint32_t X = 0; X < Side; ++X)
    {
        const auto D = Distance(X, Recipe.Crest);
        const float Ridge = 1.f - static_cast<float>(std::min(D, Side - D)) / 8.f;
        const float Envelope = 1.f - static_cast<float>(Distance(Y, Side / 2)) / 16.f;
        Initial.Cells[Y * Side + X] = {.125f + .625f * Ridge * Envelope,
                                       static_cast<float>(Recipe.WetPercent) / 100.f};
    }
    return Initial;
}

bool Advance(const FField& Before, const FForcing& Input, FField& After)
{
    if (&Before == &After || Before.Step == std::numeric_limits<std::uint64_t>::max()
        || !Valid(Before) || !Valid(Input)) return false;
    auto Next = Before;
    ++Next.Step;
    for (auto& Cell : Next.Cells)
        Cell.Wetness = std::min(1.f, Cell.Wetness * .9375f + Input.Rain);

    // Periodic X rows. Each directed edge transports the same amount out of
    // its donor and into its receiver. Heights come from the previous step.
    const auto Offset = Input.Wind < 0.f ? Side - 1 : 1u;
    const float Rate = std::abs(Input.Wind) * .25f;
    for (std::uint32_t Y = 0; Y < Side; ++Y)
    for (std::uint32_t X = 0; X < Side; ++X)
    {
        const auto A = Y * Side + X;
        const auto B = Y * Side + (X + Offset) % Side;
        const float Flux = Rate * Before.Cells[A].Height * (1.f - Before.Cells[B].Height)
                         * (1.f - Next.Cells[A].Wetness) * (1.f - Next.Cells[B].Wetness);
        Next.Cells[A].Height -= Flux;
        Next.Cells[B].Height += Flux;
    }

    // A compacted footprint changes height locally. It does not wrap over
    // the edge of the patch, and overlapping depressions stop at the floor.
    for (const auto& P : Input.Prints)
    for (auto Y = P.Y ? P.Y - 1 : 0u; Y <= std::min(P.Y + 1, Side - 1); ++Y)
    for (auto X = P.X ? P.X - 1 : 0u; X <= std::min(P.X + 1, Side - 1); ++X)
    {
        const auto Falloff = 1u << (Distance(P.X, X) + Distance(P.Y, Y));
        auto& Height = Next.Cells[Y * Side + X].Height;
        Height = std::max(0.f, Height - P.Depth / static_cast<float>(Falloff));
    }
    if (!Valid(Next)) return false;
    After = Next;
    return true;
}

bool SampleAt(const FField& Field, float X, float Y, FCell& Result) noexcept
{
    ComputeField::FGridTriangle Face;
    if (!ComputeField::LocateTriangleBC(Side, Side, X, Y, Face)) return false;
    const auto& A = Field.Cells[Face.Indices[0]];
    const auto& B = Field.Cells[Face.Indices[1]];
    const auto& C = Field.Cells[Face.Indices[2]];
    if (!ValidCell(A) || !ValidCell(B) || !ValidCell(C)) return false;
    Result = {Face.Mix(A.Height,B.Height,C.Height), Face.Mix(A.Wetness,B.Wetness,C.Wetness)};
    return true;
}
}
