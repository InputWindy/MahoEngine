// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetFormat.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho
{
// Synchronous, pre-cluster build step. Nothing retained from the evaluator.
// A LOD's vertices are split at material seams, not at triangle boundaries.
// One output supplies all consumers including depth, shadows and NanoMesh.
// Rebuild derived clusters, normals where necessary and world bounds before
// publishing a changed revision. A shader-only override does not rebake shape.
template<class T>
struct TBakedSurfaceMesh
{
    FMeshAssetMeta Meta;
    std::vector<T> Levels;
};

// Evaluate(level, slot, vertex) edits a private vertex copy in local space.
// Skinning assignments are preserved. The caller owns any reconstruction
// of normals and tangents after deformation. Degenerate bases are rejected.
// Return false to reject the whole asset. Exceptions propagate to the cooker,
// leaving source data untouched. Reject stale meshlets rather than retaining
// their pre-deformation topology and bounds.
template<class T, class F>
requires (std::is_same_v<T,FStaticMeshLodPayload> || std::is_same_v<T,FSkinnedMeshLodPayload>)
[[nodiscard]] std::optional<TBakedSurfaceMesh<T>> BakeSurfaceVertices(
    const FMeshAssetMeta& Source, std::span<const T> Levels, F&& Evaluate)
{
    if (!IsValidMeshMeta(Source) || Source.Lods.size() != Levels.size()
        || Source.bIsSkinned != std::is_same_v<T,FSkinnedMeshLodPayload>) return {};
    TBakedSurfaceMesh<T> Result{Source,{}};
    Result.Levels.resize(Levels.size());
    auto& Meta = Result.Meta;
    // Retain conservative author bounds, e.g. a skinned animation envelope.
    for (auto& Lod : Meta.Lods)
    {
        const auto& Input = Levels[Lod.LodIndex];
        auto& Output = Result.Levels[Lod.LodIndex];
        if (Lod.MeshletCount || Input.Vertices.size()!=Lod.VertexCount || Input.Indices.size()!=Lod.IndexCount)
            return {};
        Output.Indices.resize(Lod.IndexCount);
        Output.Vertices.reserve(Lod.VertexCount);
        struct FMapping { std::uint32_t Slot = UINT32_MAX, Index = 0; };
        std::vector<FMapping> Remap(Lod.VertexCount);
        std::vector<std::vector<const FMeshSubmeshDesc*>> BySlot(Meta.MaterialSlots.size());
        for (const auto& Section : Lod.Submeshes) BySlot[Section.MaterialSlot].push_back(&Section);
        for (const auto& Group : BySlot)
            for (const auto* Section : Group)
            {
                const auto Slot = Section->MaterialSlot;
                const auto End = Section->IndexOffset + Section->IndexCount;
                for (auto I = Section->IndexOffset; I < End; ++I)
                {
                    const auto SourceIndex = Input.Indices[I];
                    if (SourceIndex >= Lod.VertexCount) return {};
                    auto& Entry = Remap[SourceIndex];
                    if (Entry.Slot != Slot)
                    {
                        if (Output.Vertices.size() >= KAssetMaxPodElements) return {};
                        const auto& Original = Input.Vertices[SourceIndex];
                        auto V = Original;
                        const auto Finite = [](float X) { return std::isfinite(X); };
                        if (!Evaluate(Lod.LodIndex, Slot, V)
                            || !std::ranges::all_of(V.Position,Finite) || !std::ranges::all_of(V.Normal,Finite)
                            || !std::ranges::all_of(V.Tangent,Finite) || !std::ranges::all_of(V.UV0,Finite)) return {};
                        if constexpr (std::is_same_v<T,FSkinnedMeshLodPayload>)
                        {
                            if (!std::ranges::equal(V.BoneIndices, Original.BoneIndices)
                                || !std::ranges::equal(V.BoneWeights, Original.BoneWeights)
                                || std::ranges::all_of(V.BoneWeights, [](auto W) { return !W; })) return {};
                        }
                        const auto& N = V.Normal;
                        const auto& U = V.Tangent;
                        const float X = N[1]*U[2]-N[2]*U[1], Y = N[2]*U[0]-N[0]*U[2], Z = N[0]*U[1]-N[1]*U[0];
                        const float AreaSq = X*X + Y*Y + Z*Z;
                        if (U[3] == 0 || !Finite(AreaSq) || AreaSq == 0) return {};
                        for (unsigned K=0; K<3; ++K)
                        {
                            Meta.BoundsMin[K] = std::min(Meta.BoundsMin[K],V.Position[K]);
                            Meta.BoundsMax[K] = std::max(Meta.BoundsMax[K],V.Position[K]);
                        }
                        const float Radius = std::hypot(V.Position[0],V.Position[1],V.Position[2]);
                        if (!Finite(Radius)) return {};
                        Meta.BoundingRadius = std::max(Meta.BoundingRadius,Radius);
                        Entry = {Slot,static_cast<std::uint32_t>(Output.Vertices.size())};
                        Output.Vertices.push_back(V);
                    }
                    Output.Indices[I] = Entry.Index;
                }
            }
        Lod.VertexCount = static_cast<std::uint32_t>(Output.Vertices.size());
    }
    return Result;
}

// Evaluate normalized coverage at texel centres. Bake before mip generation.
// Preserve all RGB bytes and use the same alpha image on every coverage pass.
using FSurfaceTexel = std::array<std::uint8_t,4>;
template<class F>
[[nodiscard]] std::optional<std::vector<FSurfaceTexel>> BakeSurfaceCoverage(
    std::uint32_t Width, std::uint32_t Height, std::span<const FSurfaceTexel> Albedo, F&& Evaluate)
{
    if (!Width || !Height || std::uint64_t{Width} * Height != Albedo.size()) return {};
    std::vector<FSurfaceTexel> Out(Albedo.begin(), Albedo.end());
    for (std::uint32_t Y=0; Y<Height; ++Y)
        for (std::uint32_t X=0; X<Width; ++X)
        {
            auto& Pixel = Out[std::size_t{Y}*Width+X];
            const auto Alpha = Evaluate((float(X)+.5f)/float(Width), (float(Y)+.5f)/float(Height),
                                        static_cast<const FSurfaceTexel&>(Pixel));
            if (!(Alpha >= 0 && Alpha <= 1)) return {};
            Pixel[3] = static_cast<std::uint8_t>(std::lround(Alpha * 255));
        }
    return Out;
}
} // namespace Maho
