// Copyright (c) 2026 Maho Engine contributors.
#include <GPUDriven/CascadeCasters.h>
#include "ShadowSections.h"
#include "ShadowBuffers.h"

#include <array>
#include <tuple>
#include <unordered_map>

namespace Maho::GPUDriven
{
namespace
{
using U32 = std::uint32_t;
using namespace Shadow;

struct FRange
{
    U32 Start, Count, Image;
    float MinTexel, MaxTexel, Cutoff, Opacity;
    U32 Program;
    FShaderFloat4 UVScaleOffset;
};

class FCascadeCasters final : public ICascadeCasters
{
    Private::TShadowBuffers<2> Buffers;
    std::vector<FRange> Ranges;
    std::vector<FSurfaceImage> Images;
    FMaterialSilhouettes Silhouettes;

public:
    explicit FCascadeCasters(IRHIResources& Device) : Buffers(Device) {}

    bool Build(const FShadowScene& Input, std::string& Error)
    {
        std::vector<Private::FShadowSection> Selected;
        if (!Private::SelectShadowSections(Input, Selected, Error)) return false;
        Silhouettes = CollectSilhouettes(Input.Surfaces);
        if (!Silhouettes.IsValid())
        {
            Error = "Invalid cascade silhouette expression";
            return false;
        }
        std::erase_if(Selected, [&](const auto& S)
        {
            return Private::ConstantHole(Input.Surfaces[S.Candidate->Draw.MaterialIndex]);
        });
        if (Selected.empty()) return true;

        const auto Fail = [&](const char* Reason) { Error = Reason; return false; };
        std::size_t Count = 0;
        std::vector<U32> ByRow(Input.Surfaces.size(), UINT32_MAX);
        std::vector<U32> Programs(Input.Surfaces.size());
        for (std::size_t I=0; I<Programs.size(); ++I)
        {
            Programs[I] = Silhouettes.Find(Input.Surfaces[I].Program.Silhouette);
            if (Programs[I] == UINT32_MAX) return Fail("Missing cascade silhouette program");
        }
        std::unordered_map<U32, U32> ByTexture;
        for (const auto& S : Selected)
        {
            const auto& C = *S.Candidate;
            if (C.IndexCount > UINT32_MAX - Count) return Fail("Cascade index address overflow");
            Count += C.IndexCount;
            const auto Row = C.Draw.MaterialIndex;
            const auto& Surface = Input.Surfaces[Row];
            const auto& Image = Surface.Albedo;
            if (Surface.Blend != ESurfaceBlend::Masked || !Image.Texture.IsValid() || ByRow[Row] != UINT32_MAX)
                continue;
            if (!Shadow::Detail::IsCascadeMask(Image.Desc)) return Fail("Invalid cascade alpha image");
            const auto [It, Added] = ByTexture.emplace(Image.Texture.Index, static_cast<U32>(Images.size()));
            if (Added)
            {
                Images.push_back(Image);
                Images.back().Desc.DebugName = "CSM.Alpha";
            }
            else
            {
                const auto& Prior = Images[It->second];
                const auto& A = Prior.Desc;
                const auto& B = Image.Desc;
                if (Prior.Texture != Image.Texture || A.Format != B.Format || A.Width != B.Width || A.Height != B.Height
                    || A.MipLevels != B.MipLevels || A.Usage != B.Usage)
                    return Fail("Inconsistent cascade alpha image");
            }
            ByRow[Row] = It->second;
        }

        // Depth is order independent. Coalesce materials and identical LOD
        // windows once, rather than emitting an RDG draw per instance per view.
        const auto Key = [&](const Private::FShadowSection& S)
        {
            const auto Row = S.Candidate->Draw.MaterialIndex;
            const auto Image = ByRow[Row];
            const auto& Surface = Input.Surfaces[Row];
            const bool Masked = Surface.Blend == ESurfaceBlend::Masked;
            const auto& UV = Surface.UVScaleOffset;
            const auto Transform = Programs[Row] && Image != UINT32_MAX
                ? FShaderFloat4{UV.X,UV.Y,UV.Z,UV.W} : FShaderFloat4{1,1,0,0};
            return std::tuple{S.MinTexel, S.MaxTexel, Image,
                Masked ? Surface.AlphaCutoff : 0.f, Masked ? Surface.Color.W : 1.f, Programs[Row], Transform};
        };
        if (!std::ranges::is_sorted(Selected, {}, Key)) std::ranges::stable_sort(Selected, {}, Key);
        Private::FShadowRemap Remap(Input);
        std::vector<FCascadeVertex> Vertices;
        std::vector<U32> Indices;
        Vertices.reserve(Private::ShadowVertexReserve(Input.Scene, Count));
        Indices.reserve(Count);
        const Private::FShadowSection* Previous = nullptr;
        for (const auto& Section : Selected)
        {
            const auto& C = *Section.Candidate;
            const auto Row = C.Draw.MaterialIndex;
            const auto& Transform = Input.Surfaces[Row].UVScaleOffset;
            const auto [Low, High, Image, Cutoff, Opacity, Program, UVScaleOffset] = Key(Section);
            const bool Masked = Image != UINT32_MAX;
            const auto Source = std::span(Input.Scene.Indices).subspan(C.Draw.IndexOffset, C.IndexCount);
            if (!Remap.Map(C, Source, Masked || Program ? Row : UINT32_MAX, Vertices.size(),
                [&](const FShaderFloat3& P, FQuantizedUV UV)
                {
                    auto& V = Vertices.emplace_back();
                    V.Position = P;
                    if (Masked && !Private::ShadowUV(Transform, UV, V.UV)) return false;
                    if (Program) V.UV = DecodeQuantizedUV(UV);
                    return true;
                })) return Fail("Invalid cascade vertex, deformation, height sample or mask UV");
            if (!Previous || Key(*Previous) != Key(Section))
                Ranges.push_back({static_cast<U32>(Indices.size()), 0, Image, Low, High,
                                  Cutoff, Opacity, Program, UVScaleOffset});
            Ranges.back().Count += C.IndexCount;
            Previous = &Section;
            for (const auto I : Source) Indices.push_back(Remap[I]);
        }
        using U = ERHIBufferUsage;
        return Buffers.Upload({{
            {"CSM.Vertices", U::Vertex, std::as_bytes(std::span(Vertices))},
            {"CSM.Indices", U::Index, std::as_bytes(std::span(Indices))}
        }}) || Fail("Cascade buffer allocation or staging failed");
    }

    void OnDeviceFault() noexcept override { Buffers.OnDeviceFault(); }
    void OnSubmission(const FRDGExecution& Execution) const noexcept override { Buffers.Observe(Execution); }

    bool Import(FRDGGraphView& Graph, std::span<const FShaderMatrix4> Matrices, U32 Tile,
                FCascadeGeometry& Out) const override
    {
        if (!Tile || Matrices.empty() || Matrices.size() > 4) return false;
        std::array<float,4> Texel{};
        for (std::size_t I = 0; I < Matrices.size(); ++I)
        {
            const auto& M = Matrices[I];
            // The fitted projections are orthographic and square. Use
            // the finer axis for non-square orthographic projections.
            const auto Scale = std::max(std::hypot(M[0], M[4], M[8]), std::hypot(M[1], M[5], M[9]));
            if (M[3] || M[7] || M[11] || M[15] != 1.f || !std::isfinite(Scale) || !(Scale > 0))
                return false;
            Texel[I] = static_cast<float>(2. / (double(Scale) * Tile));
            if (!std::isfinite(Texel[I]) || !(Texel[I] > 0)) return false;
        }
        if (!Buffers.Record(Graph, "CSM.UploadGeometry")) return false;
        std::vector<FCascadeDraw> Draws;
        std::vector<FRDGTextureHandle> Masks(Images.size());
        for (const auto& R : Ranges)
        {
            U32 Levels = 0;
            for (U32 I = 0; I < Matrices.size(); ++I)
                if (Texel[I] >= R.MinTexel && (!R.MaxTexel || Texel[I] < R.MaxTexel)) Levels |= 1u << I;
            if (!Levels) continue;
            FRDGTextureHandle Alpha{};
            if (R.Image != UINT32_MAX)
            {
                auto& Handle = Masks[R.Image];
                if (!Handle.IsValid())
                {
                    const auto& A = Images[R.Image];
                    Handle = Graph.ImportExternalTexture(A.Desc.DebugName, A.Texture, A.Desc);
                    if (!Handle.IsValid()) return false;
                }
                Alpha = Handle;
            }
            // World bounds can differ by a few ulps even for identical
            // instances. Merge only after resolving their exact level bits.
            if (!Draws.empty())
            {
                auto& Last = Draws.back();
                if (Last.FirstIndex + Last.IndexCount == R.Start && Last.Levels == Levels
                    && Last.Alpha == Alpha && Last.Cutoff == R.Cutoff && Last.Opacity == R.Opacity
                    && Last.Program == R.Program && Last.UVScaleOffset == R.UVScaleOffset)
                {
                    Last.IndexCount += R.Count;
                    continue;
                }
            }
            Draws.push_back({R.Start, R.Count, Alpha, R.Cutoff, R.Opacity, Levels, R.Program, R.UVScaleOffset});
        }
        FCascadeGeometry Result{};
        if (!Draws.empty())
        {
            Result.Vertices = Buffers[0].Import(Graph, ERHIBufferState::VertexInput);
            Result.Indices = Buffers[1].Import(Graph, ERHIBufferState::IndexInput);
            const auto* Frozen = Graph.AllocObject<std::vector<FCascadeDraw>>(std::move(Draws));
            if (!Result.Vertices.IsValid() || !Result.Indices.IsValid() || !Frozen) return false;
            Result.Draws = *Frozen;
            if (std::ranges::any_of(*Frozen, [](const FCascadeDraw& D){ return D.Program != 0; }))
                Result.Silhouettes = &Silhouettes;
        }
        Out = Result;
        return true;
    }
};
} // namespace

std::unique_ptr<Shadow::ICascadeCasters> CreateCascadeCasters(
    IRHIResources& Device, const FShadowScene& Input, std::string& Error)
{
    Error.clear();
    if (!Device.IsInitialized())
    {
        Error = "Cascade casters require an initialized device";
        return {};
    }
    auto Casters = std::make_unique<FCascadeCasters>(Device);
    if (!Casters->Build(Input, Error)) return {};
    return Casters;
}
} // namespace Maho::GPUDriven
