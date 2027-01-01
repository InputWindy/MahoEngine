// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace Maho::ComputeField
{
// Row-major A B / C D cells split on B-C. Coordinates are in grid units,
// including the last row and column. Indices and weights can be reused for
// any number of attributes on exactly the same geometry.
struct FGridTriangle
{
    std::array<std::size_t,3> Indices{};
    std::array<float,3> Weights{};
    [[nodiscard]] constexpr float Mix(float A,float B,float C) const noexcept
    {
        return A*Weights[0]+B*Weights[1]+C*Weights[2];
    }
};

[[nodiscard]] inline bool LocateTriangleBC(std::uint32_t Width,std::uint32_t Height,
                                           float X,float Y,FGridTriangle& Out) noexcept
{
    if (Width<2 || Height<2 || Width>std::numeric_limits<std::size_t>::max()/Height ||
        !(X>=0 && Y>=0 && double(X)<=Width-1 && double(Y)<=Height-1)) return false;
    const auto Col=std::min(static_cast<std::uint32_t>(X),Width-2);
    const auto Row=std::min(static_cast<std::uint32_t>(Y),Height-2);
    const auto A=std::size_t(Row)*Width+Col;
    const double U=double(X)-Col, V=double(Y)-Row;
    if (U+V<=1)
        Out={{A,A+1,A+Width},{float(1-U-V),float(U),float(V)}};
    else
        Out={{A+Width,A+1,A+Width+1},{float(1-U),float(1-V),float(U+V-1)}};
    return true;
}
} // namespace Maho::ComputeField
