// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "ShadowVertex.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace Maho::GPUDriven::Private
{
// Every section of an object uses the same diameter. Authored thresholds
// refer to a 1024-pixel view. A zero upper endpoint means unbounded.
struct FShadowSection
{
    const FCandidate* Candidate;
    float MinTexel = 0, MaxTexel = 0;
};

inline bool SelectShadowSections(const FShadowScene& Input, std::vector<FShadowSection>& Selected,
                                 std::string& Error)
{
    const auto Fail = [&](const char* Reason) { Error = Reason; return false; };
    const auto& Scene = Input.Scene;
    const auto Rows = Input.Surfaces;
    constexpr auto Largest = std::numeric_limits<float>::max();
    if (Scene.bRequiresVirtualCut) return Fail("Use the source scene before a camera-specific virtual cut");
    if (Rows.size() > UINT32_MAX || Scene.Candidates.size() > UINT32_MAX
        || Scene.Objects.size() > UINT32_MAX || Scene.VertexDomains.size() != Scene.Vertices.size()
        || Scene.QuantizationBounds.size() > std::size_t{UINT16_MAX} + 1
        || !std::ranges::equal(Scene.Materials, Rows, {}, std::identity{}, &FSurface::Material))
        return Fail("Invalid shadow surface or geometry table");
    if (!Input.Mask) return true;

    if (Input.Mask == UINT32_MAX) Selected.reserve(Scene.Candidates.size());
    std::vector<const FCandidate*> Last(Scene.Objects.size());
    for (std::size_t I = 0; I < Scene.Candidates.size(); ++I)
    {
        const auto& C = Scene.Candidates[I];
        if (!(C.VisibilityMask & Input.Mask)) continue;
        const auto& D = C.Draw;
        if (C.Batch >= Scene.Batches.size() || D.ObjectIndex >= Last.size() || D.MaterialIndex >= Rows.size())
            return Fail("Invalid shadow batch, object or material index");
        const auto& Batch = Scene.Batches[C.Batch];
        if (I < Batch.First || I - Batch.First >= Batch.Count || !C.IndexCount || C.IndexCount % 3
            || D.IndexOffset >= Scene.Indices.size() || C.IndexCount > Scene.Indices.size() - D.IndexOffset)
            return Fail("Invalid shadow batch or index range");

        const auto& H = C.HalfSize;
        if (!(H[0] >= 0 && H[0] <= Largest && H[1] >= 0 && H[1] <= Largest && H[2] >= 0 && H[2] <= Largest))
            return Fail("Invalid shadow bounds");
        const float Low = C.Center[3], High = H[3];
        auto& Prev = Last[D.ObjectIndex];
        if (!(Low == -1 || Low > 0) || !(High > 0 && High > Low && High <= Largest)
            || (!Prev && High != Largest)) return Fail("Invalid or incomplete shadow LOD range");
        if (Prev)
        {
            if (High != (Low == Prev->Center[3] ? Prev->HalfSize[3] : Prev->Center[3]))
                return Fail("Shadow LOD windows must be ordered and continuous");
            for (unsigned K = 0; K < 3; ++K)
                if (H[K] != Prev->HalfSize[K]) return Fail("Inconsistent shadow LOD projection scale");
        }
        Prev = &C;
        const auto& S = Rows[D.MaterialIndex];
        if (S.Blend == ESurfaceBlend::Translucent) continue;
        if (!S.Material.IsValid() || S.Blend > ESurfaceBlend::Masked || !S.UVScaleOffset.IsFinite()
            || (S.Blend == ESurfaceBlend::Opaque && !S.Program.Silhouette.Coverage.empty())
            || !(S.Color.W >= 0 && S.Color.W <= 1 && S.AlphaCutoff >= 0 && S.AlphaCutoff <= 1))
            return Fail("Invalid shadow caster material");
        if (S.Blend == ESurfaceBlend::Masked && !S.Albedo.Texture.IsValid())
        {
            if (S.Albedo.Texture != FRHITextureHandle{} || S.Albedo.BindlessIndex != KInvalidBindlessIndex)
                return Fail("Incomplete shadow mask binding");
        }
        auto& Section = Selected.emplace_back(FShadowSection{&C});
        if (Low == -1 && High == Largest) continue;
        // Squaring a binary32 extent in binary64 cannot overflow or underflow.
        const double Width = std::sqrt(double(H[0])*H[0] + double(H[1])*H[1] + double(H[2])*H[2]) * (2. / 1024.);
        if (!(Width > 0 && std::isfinite(Width))) return Fail("Invalid shadow diameter");
        if (High != Largest) Section.MinTexel = static_cast<float>(Width / High);
        if (Low > 0) Section.MaxTexel = static_cast<float>(Width / Low);
        if (!std::isfinite(Section.MinTexel) || !std::isfinite(Section.MaxTexel)
            || (High != Largest && !Section.MinTexel) || (Low > 0 && Section.MaxTexel <= Section.MinTexel))
            return Fail("Unrepresentable shadow LOD boundary");
    }
    for (const auto* C : Last)
        if (C && C->Center[3] != -1) return Fail("Missing coarsest shadow LOD");
    return true;
}

// Bound capacity by the referenced indices, without reserving six copies
// per vertex for a dense triangle grid. Grow as needed for sparse meshes.
inline std::size_t ShadowVertexReserve(const FScene& Scene, std::size_t Count) noexcept
{
    return std::min(Count, std::max({Count / 3, Scene.Vertices.size(), Scene.SkinVertices.size()}));
}

// Retain even a constant hole until explicit NanoMesh bindings have been checked.
inline bool ConstantHole(const FSurface& S) noexcept
{
    return S.Blend == ESurfaceBlend::Masked && !S.Albedo.Texture.IsValid()
        && S.Program.Silhouette.Coverage.empty() && S.Color.W < S.AlphaCutoff;
}

inline bool ShadowUV(const FVec4& Transform, FQuantizedUV UV, FShaderFloat2& Out) noexcept
{
    const auto Decoded = DecodeQuantizedUV(UV);
    Out = {Decoded[0] * Transform.X + Transform.Z, Decoded[1] * Transform.Y + Transform.W};
    return std::isfinite(Out[0]) && std::isfinite(Out[1]);
}

// Reuse a transformed vertex across sections only when all its inputs match.
// Changing objects or UV transforms starts a fresh range without clearing
// the remap. Local indices keep scratch memory proportional to one mesh.
class FShadowRemap
{
    FShadowVertices Reader;
    std::vector<std::uint32_t> Remap;
    std::uint32_t Object = UINT32_MAX, Batch = 0, Base = 0, Binding = 0, First = 0;
public:
    explicit FShadowRemap(const FShadowScene& Input) : Reader(Input.Scene, Input.Heights) {}

    template<class TAppend>
    bool Map(const FCandidate& C, std::span<const std::uint32_t> Source, std::uint32_t Group,
             std::size_t Start, TAppend Append)
    {
        if (Start >= UINT32_MAX) return false;
        if (Object != C.Draw.ObjectIndex || Batch != C.Batch || Base != C.Draw.VertexOffset || Binding != Group)
        {
            if (!Reader.Select(C)) return false;
            First = static_cast<std::uint32_t>(Start);
            Object = C.Draw.ObjectIndex;
            Batch = C.Batch;
            Base = C.Draw.VertexOffset;
            Binding = Group;
        }
        std::size_t Next = Start;
        for (const auto I : Source)
        {
            if (I >= Reader.Count()) return false;
            if (I >= Remap.size()) Remap.resize(std::size_t{I} + 1, UINT32_MAX);
            auto& Mapped = Remap[I];
            if (Mapped != UINT32_MAX && Mapped >= First) continue;
            FShaderFloat3 P;
            FQuantizedUV UV;
            if (Next >= UINT32_MAX || !Reader.Read(I, P, UV, Group != UINT32_MAX) || !Append(P, UV)) return false;
            Mapped = static_cast<std::uint32_t>(Next++);
        }
        return true;
    }
    std::uint32_t operator[](std::uint32_t I) const noexcept { return Remap[I]; }
};
} // namespace Maho::GPUDriven::Private
