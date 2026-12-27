// Adapted from Maho2 GPUDriven and NanoMesh (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <Material/VertexFactories/QuantizedCodec.h>
#include <NanoMesh/INanoMesh.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace Maho::GPUDriven::Private
{
// The NMC3 directory contains every cluster sphere even when only roots
// are available. Give every page of a file exactly the same position grid.
// Account for the power-of-two disk grid's half step and floating rounding.
inline bool NanoBounds(const FNanoMeshAsset& Asset, FQuantizedBounds& Bounds)
{
    constexpr float KMaximum = std::numeric_limits<float>::max();
    if (Asset.Clusters.empty()) return false;
    std::array<double, 3> Low{KMaximum, KMaximum, KMaximum}, High{-KMaximum, -KMaximum, -KMaximum};
    for (const auto& C : Asset.Clusters)
    {
        const auto& S = C.Bounds;
        const std::array<float,3> P{S.Center.X, S.Center.Y, S.Center.Z};
        if (!S.Center.IsFinite() || !std::isfinite(S.Radius) || S.Radius < 0) return false;
        for (unsigned I = 0; I < 3; ++I)
        {
            Low[I] = std::min(Low[I], double(P[I]) - S.Radius);
            High[I] = std::max(High[I], double(P[I]) + S.Radius);
        }
    }
    double Span = 0, Magnitude = 0;
    for (unsigned I = 0; I < 3; ++I)
    {
        Span = std::max(Span, High[I] - Low[I]);
        Magnitude = std::max({Magnitude, std::abs(Low[I]), std::abs(High[I])});
    }
    // One full step at the precision limit bounds the half step after
    // rounding the permitted precision down to the next power of two.
    const double Padding = std::max({5.e-4, Span / ((1u << KNanoMeshMaxPositionQuantizationBits) - 2u),
                                     Magnitude / (INT32_MAX - 1.)})
        + 8. * std::numeric_limits<float>::epsilon() * Magnitude;
    for (unsigned I = 0; I < 3; ++I)
    {
        if (Low[I] - Padding < -KMaximum || High[I] + Padding > KMaximum) return false;
        Bounds.Min[I] = std::nextafter(static_cast<float>(Low[I] - Padding), -KMaximum);
        const double Delta = High[I] + Padding - Bounds.Min[I];
        if (Delta > KMaximum) return false;
        Bounds.Extent[I] = std::nextafter(static_cast<float>(Delta), KMaximum);
        if (double(Bounds.Min[I]) + Bounds.Extent[I] > KMaximum) return false;
    }
    return true;
}
} // namespace Maho::GPUDriven::Private
