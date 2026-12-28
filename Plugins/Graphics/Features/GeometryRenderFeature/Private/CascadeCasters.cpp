// Copyright (c) 2026 Maho Engine contributors.
#include <GPUDriven/CascadeCasters.h>
#include "ShadowSections.h"
#include "ShadowBuffers.h"

#include <array>
#include <tuple>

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
    U32 InputRow;
    bool VertexDisplacement;
};

class FCascadeCasters final : public ICascadeCasters
{
    Private::TShadowBuffers<3> Buffers;
    std::vector<FRange> Ranges;
    std::vector<FSurfaceImage> Images;
    std::vector<U32> Samples;
    U32 ProgramVertexCount = 0;
    FMaterialSilhouettes Silhouettes;

public:
    explicit FCascadeCasters(IRHIResources& Device) : Buffers(Device) {}

    bool Build(const FShadowScene& Input, const FRHICapabilities& Caps, std::string& Error)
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
        std::size_t Count = 0, ProgramIndices = 0;
        std::vector<U32> ByRow(Input.Surfaces.size(), UINT32_MAX);
        std::vector<U32> Programs(Input.Surfaces.size());
        for (std::size_t I=0; I<Programs.size(); ++I)
        {
            Programs[I] = Silhouettes.Find(Input.Surfaces[I].Program.Silhouette);
            if (Programs[I] == UINT32_MAX) return Fail("Missing cascade silhouette program");
        }
        Private::FShadowInputs Extra;
        Private::FShadowImages Registry{Caps, Images, {}, {}};
        std::vector<U32> InputRows;
        U32 RowCount = 0;
        for (const auto& S : Selected)
        {
            const auto& C = *S.Candidate;
            if (C.IndexCount > UINT32_MAX - Count) return Fail("Cascade index address overflow");
            Count += C.IndexCount;
            const auto Row = C.Draw.MaterialIndex;
            const auto& Surface = Input.Surfaces[Row];
            if (S.Programmed)
            {
                ProgramIndices += C.IndexCount;
                if (InputRows.empty())
                {
                    Extra.Layout = FSilhouetteLayout(Silhouettes);
                    InputRows.resize(Input.Surfaces.size(), UINT32_MAX);
                }
                if (InputRows[Row] == UINT32_MAX)
                {
                    if (!Extra.AddMaterial(Surface, Registry, &Samples))
                        return Fail("Invalid cascade silhouette sample, constant or storage range");
                    InputRows[Row] = Extra.Layout.MaterialWords() ? RowCount++ : 0;
                }
            }
            const auto& Image = Surface.Albedo;
            if (Surface.Blend != ESurfaceBlend::Masked || !Image.Texture.IsValid() || ByRow[Row] != UINT32_MAX)
                continue;
            if (!Shadow::Detail::IsCascadeMask(Image.Desc) || !Registry.Add(Image, ByRow[Row], false))
                return Fail("Invalid or inconsistent cascade alpha image");
        }
        std::ranges::sort(Samples);
        Samples.erase(std::unique(Samples.begin(), Samples.end()), Samples.end());

        // Depth is order independent. Coalesce materials and identical LOD
        // windows once, rather than emitting an RDG draw per instance per view.
        // Publish program vertices first. Static casters share no indices
        // with this prefix and need no reserved columns in ProgramInputs.
        const auto Key = [&](const Private::FShadowSection& S)
        {
            const auto Row = S.Candidate->Draw.MaterialIndex;
            const auto Image = ByRow[Row];
            const auto& Surface = Input.Surfaces[Row];
            const bool Masked = Surface.Blend == ESurfaceBlend::Masked;
            const auto& UV = Surface.UVScaleOffset;
            const auto Program = S.Programmed ? Programs[Row] : 0u;
            const auto Transform = Program && Image != UINT32_MAX
                ? FShaderFloat4{UV.X,UV.Y,UV.Z,UV.W} : FShaderFloat4{1,1,0,0};
            return std::tuple{Program == 0, S.MinTexel, S.MaxTexel, Image,
                Masked ? Surface.AlphaCutoff : 0.f, Masked ? Surface.Color.W : 1.f, Program, Transform,
                Program ? InputRows[Row] : 0u, !Program || !S.DisableDisplacement};
        };
        if (!std::ranges::is_sorted(Selected, {}, Key)) std::ranges::stable_sort(Selected, {}, Key);
        Private::FShadowRemap Remap(Input);
        std::vector<FCascadeVertex> Vertices;
        std::vector<U32> Indices;
        Vertices.reserve(Private::ShadowVertexReserve(Input.Scene, Count));
        const auto VertexWords = Extra.Layout.VertexWords();
        const auto WordLimit = std::min<std::uint64_t>(UINT32_MAX, Caps.MaxStorageBufferRange / 4);
        const auto VertexLimit = VertexWords ? (WordLimit - Extra.Materials.size()) / VertexWords : UINT32_MAX;
        if (VertexWords)
            Extra.Vertices.reserve(std::min<std::uint64_t>(Private::ShadowVertexReserve(Input.Scene, ProgramIndices),
                                                           VertexLimit)*VertexWords);
        Indices.reserve(Count);
        const Private::FShadowSection* Previous = nullptr;
        for (const auto& Section : Selected)
        {
            const auto& C = *Section.Candidate;
            const auto Row = C.Draw.MaterialIndex;
            const auto& Transform = Input.Surfaces[Row].UVScaleOffset;
            const auto [Static, Low, High, Image, Cutoff, Opacity, Program, UVScaleOffset, InputRow,
                        VertexDisplacement] = Key(Section);
            const bool Masked = Image != UINT32_MAX;
            const auto Source = std::span(Input.Scene.Indices).subspan(C.Draw.IndexOffset, C.IndexCount);
            if (!Remap.Map(C, Source, Masked || Program ? Row : UINT32_MAX, Vertices.size(),
                [&](const FShaderFloat3& P, FQuantizedUV UV, U32 Id)
                {
                    if (!Static && VertexWords && (Vertices.size() >= VertexLimit || !Extra.AddVertex(Input.Scene, C, Id)))
                        return false;
                    auto& V = Vertices.emplace_back();
                    V.Position = P;
                    if (Masked && !Private::ShadowUV(Transform, UV, V.UV)) return false;
                    if (Program) V.UV = DecodeQuantizedUV(UV);
                    return true;
                })) return Fail("Invalid cascade vertex, deformation, height sample or mask UV");
            if (!Previous || Key(*Previous) != Key(Section))
                Ranges.push_back({static_cast<U32>(Indices.size()), 0, Image, Low, High,
                                  Cutoff, Opacity, Program, UVScaleOffset, InputRow, VertexDisplacement});
            Ranges.back().Count += C.IndexCount;
            Previous = &Section;
            for (const auto I : Source) Indices.push_back(Remap[I]);
        }
        using U = ERHIBufferUsage;
        if (VertexWords) ProgramVertexCount = static_cast<U32>(Extra.Vertices.size() / VertexWords);
        Extra.Vertices.insert(Extra.Vertices.end(), Extra.Materials.begin(), Extra.Materials.end());
        return Buffers.Upload({{
            {"CSM.Vertices", U::Vertex, std::as_bytes(std::span(Vertices))},
            {"CSM.Indices", U::Index, std::as_bytes(std::span(Indices))},
            {"CSM.SilhouetteInputs", U::Storage, std::as_bytes(std::span(Extra.Vertices))}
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
        const auto ImportImage = [&](U32 Id)
        {
            auto& Handle = Masks[Id];
            const auto& A = Images[Id];
            if (!Handle.IsValid()) Handle = Graph.ImportExternalTexture(A.Desc.DebugName, A.Texture, A.Desc);
            return Handle;
        };
        for (const auto& R : Ranges)
        {
            U32 Levels = 0;
            for (U32 I = 0; I < Matrices.size(); ++I)
                if (Texel[I] >= R.MinTexel && (!R.MaxTexel || Texel[I] < R.MaxTexel)) Levels |= 1u << I;
            if (!Levels) continue;
            FRDGTextureHandle Alpha{};
            if (R.Image != UINT32_MAX)
            {
                Alpha = ImportImage(R.Image);
                if (!Alpha.IsValid()) return false;
            }
            // World bounds can differ by a few ulps even for identical
            // instances. Merge only after resolving their exact level bits.
            if (!Draws.empty())
            {
                auto& Last = Draws.back();
                if (Last.FirstIndex + Last.IndexCount == R.Start && Last.Levels == Levels
                    && Last.Alpha == Alpha && Last.Cutoff == R.Cutoff && Last.Opacity == R.Opacity
                    && Last.Program == R.Program && Last.UVScaleOffset == R.UVScaleOffset
                    && Last.InputRow == R.InputRow && Last.bVertexDisplacement == R.VertexDisplacement)
                {
                    Last.IndexCount += R.Count;
                    continue;
                }
            }
            Draws.push_back({R.Start, R.Count, Alpha, R.Cutoff, R.Opacity, Levels, R.Program,
                             R.UVScaleOffset, R.InputRow, R.VertexDisplacement});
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
            {
                Result.Silhouettes = &Silhouettes;
                Result.ProgramVertexCount = ProgramVertexCount;
                if (Buffers[2].Handle.IsValid())
                {
                    Result.ProgramInputs = Buffers[2].Import(Graph);
                    if (!Result.ProgramInputs.IsValid()) return false;
                }
                if (!Samples.empty())
                {
                    std::vector<FRDGTextureHandle> Handles;
                    Handles.reserve(Samples.size());
                    for (auto Id : Samples)
                        if (!Handles.emplace_back(ImportImage(Id)).IsValid()) return false;
                    const auto* Keep = Graph.AllocObject<std::vector<FRDGTextureHandle>>(std::move(Handles));
                    if (!Keep) return false;
                    Result.Textures = *Keep;
                }
            }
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
    if (!Casters->Build(Input, Device.GetCapabilities(), Error)) return {};
    return Casters;
}
} // namespace Maho::GPUDriven
