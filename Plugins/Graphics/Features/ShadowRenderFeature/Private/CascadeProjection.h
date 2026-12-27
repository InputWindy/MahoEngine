// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Math/IMath.h>
#include <RDG/PassParameters.h>

#include <algorithm>
#include <cmath>

namespace Maho::Shadow
{
struct FCascadeGrid
{
    std::uint32_t Columns, Rows;

    [[nodiscard]] static constexpr FCascadeGrid Compact(std::size_t Count) noexcept
    {
        return {Count == 1 ? 1u : 2u, Count <= 2 ? 1u : 2u};
    }
};

// Both the atlas producer and its receivers need a finite light-space Z
// axis. Receivers normalize it to compute the slope-dependent normal bias.
[[nodiscard]] inline bool IsValidCascadeProjection(const FShaderMatrix4& M) noexcept
{
    if (!std::ranges::all_of(M, [](float V) { return std::isfinite(V); })) return false;
    const float LengthSquared = M[2]*M[2] + M[6]*M[6] + M[10]*M[10];
    if (!std::isnormal(LengthSquared)) return false;
    // Normalize spatial axes for the invertibility test only. A wide,
    // distant cascade can have a very small but legitimate determinant.
    FMat4 Projection, Inverse;
    for (unsigned Row = 0; Row < 4; ++Row)
    {
        float Scale = std::max({std::abs(M[Row]), std::abs(M[4+Row]), std::abs(M[8+Row])});
        if (Row == 3) Scale = std::max(Scale, std::abs(M[15]));
        if (Scale == 0) return false;
        for (unsigned Col = 0; Col < 4; ++Col)
            Projection.M[4*Col+Row] = M[4*Col+Row] / Scale;
    }
    return Projection.TryInverse(Inverse);
}
} // namespace Maho::Shadow
