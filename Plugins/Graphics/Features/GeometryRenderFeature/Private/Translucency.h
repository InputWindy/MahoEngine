// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include "DrawLayers.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Maho::GPUDriven::Private
{
// Order only the transparent subset of the immutable scene. Each contiguous
// run has the same vertex bindings. The cull shader still decides visibility,
// LOD, virtual cuts and HZB for every slot, without a counter readback.
struct FTransparentRun
{
    std::uint32_t Batch, First, Count, Program;
    FDrawLayers Layers{};
};

inline bool OrderTranslucency(const FView& View, std::size_t ViewIndex, std::span<const std::uint32_t> Candidates,
    std::span<const std::uint32_t> Programs, std::vector<std::uint32_t>& Order, std::vector<FTransparentRun>& Runs)
{
    struct FKey { double Z; std::uint32_t Id; };
    const auto& M = View.ViewProjection;
    const auto& Items = View.Scene->Candidates;
    // A single pipeline and vertex binding can address any permutation.
    // Do not silently order independent runs when their depths interleave.
    if (View.TranslucentOrder)
    {
        Order.reserve(Candidates.size());
        for (const auto Id : Candidates)
        {
            const auto& Item = Items[Id];
            if (!(Item.VisibilityMask & View.VisibilityMask) || !Item.Intent.Allows(View.Purpose(ViewIndex))) continue;
            const auto Program = Programs[Item.Draw.MaterialIndex];
            if (View.Scene->Batches[Item.Batch].Geometry != EGeometry::Rigid) return false;
            if (Runs.empty()) Runs.push_back({Item.Batch,0,0,Program,{}});
            auto& Run = Runs.front();
            if (Run.Batch != Item.Batch || Run.Program != Program) return false;
            ++Run.Count;
            Run.Layers.Include(Item);
            Order.push_back(Id);
        }
        return true;
    }
    std::vector<FKey> Keys;
    Keys.reserve(Candidates.size());
    for (const auto Id : Candidates)
    {
        const auto& Item = Items[Id];
        if (!(Item.VisibilityMask & View.VisibilityMask) || !Item.Intent.Allows(View.Purpose(ViewIndex))) continue;
        const auto& C = Item.Center;
        const auto Axis = [&](unsigned I)
        {
            return double(M[I])*C[0] + double(M[I+4])*C[1] + double(M[I+8])*C[2] + M[I+12];
        };
        const auto W = Axis(3), Z = Axis(2);
        if (!std::isfinite(W) || !std::isfinite(Z)) return false;
        // Reverse depth. A section straddling the eye is nearest.
        Keys.push_back({W > 0 ? Z / W : std::numeric_limits<double>::max(), Id});
    }
    std::ranges::sort(Keys, [](const FKey& A, const FKey& B)
    {
        return A.Z == B.Z ? A.Id < B.Id : A.Z < B.Z;
    });
    Order.reserve(Keys.size());
    for (const auto& Key : Keys)
    {
        const auto Batch = Items[Key.Id].Batch;
        const auto Program=Programs[Items[Key.Id].Draw.MaterialIndex];
        if (Runs.empty() || Runs.back().Batch != Batch || Runs.back().Program != Program)
            Runs.push_back({Batch, static_cast<std::uint32_t>(Order.size()), 0, Program});
        Runs.back().Layers.Include(Items[Key.Id]);
        ++Runs.back().Count;
        Order.push_back(Key.Id);
    }
    return true;
}
} // namespace Maho::GPUDriven::Private
