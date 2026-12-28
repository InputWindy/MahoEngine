// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ForwardRenderFeature/ForwardScene.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace Maho::Forward::Detail
{
// One 112-byte storage row, addressed as 28 words in both shader paths.
inline std::size_t MaxObjectRows(const FRenderFrameContext& Context)
{
    return static_cast<std::size_t>(std::min<std::uint64_t>(UINT32_MAX/28u,
        Context.Caps->Raw.MaxStorageBufferRange/112u));
}

inline bool Finite(const auto& Values)
{
    return std::ranges::all_of(Values, [](float V) { return std::isfinite(V); });
}

inline bool Nonnegative(const FShaderFloat3& Values)
{
    return std::ranges::all_of(Values, [](float V) { return V >= 0 && std::isfinite(V); });
}

inline bool Unit(const auto& V)
{
    float Sum = 0;
    for (float X : V) Sum += X*X;
    return std::abs(Sum - 1.f) < .0001f;
}

inline bool Valid(const FPointLight& Light)
{
    return Finite(Light.PositionRadius) && Light.PositionRadius[3] > 0 && Nonnegative(Light.Radiance);
}

inline bool ValidView(const FView& View)
{
    const auto& M = View.ViewProjection;
    return Finite(M) && Finite(View.Eye) && Unit(View.Forward) && Unit(View.SunDirection)
        && std::isfinite(View.Time) && Nonnegative(View.SunRadiance) && (M[3] || M[7] || M[11] || M[15]);
}

inline FRDGBufferHandle Upload(FRDGGraphView& Graph, const auto& Values, ERHIBufferUsage Usage, const char* Name)
{
    const auto Bytes = std::as_bytes(std::span(Values));
    return Graph.CreateTransientBuffer({Bytes.size(), Usage, ERHIMemoryUsage::CpuToGpu, Name}, Bytes);
}

// Both paths use the same stable order for straight alpha, including equal-depth ties.
struct FAlphaKey
{
    double Depth;
    std::uint32_t Row;
};

inline void SortAlpha(std::vector<FAlphaKey>& Keys)
{
    std::ranges::sort(Keys, [](const FAlphaKey& A, const FAlphaKey& B)
    {
        return A.Depth == B.Depth ? A.Row < B.Row : A.Depth > B.Depth;
    });
}
} // namespace Maho::Forward::Detail
