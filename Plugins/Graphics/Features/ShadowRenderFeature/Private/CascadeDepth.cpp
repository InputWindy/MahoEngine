// Copyright (c) 2026 Maho Engine contributors.
#include <ShadowRenderFeature/CSM.h>
#include <ShadowRenderFeature/CascadeProjection.h>
#include "CascadeProjection.h"

#include <RenderFramework/IRenderFeature.h>
#include <Material/SurfaceProgram.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho::Shadow
{
namespace
{
static_assert(std::is_trivially_copyable_v<FCascadeVertex> && sizeof(FCascadeVertex) == 20);
using FProjections = std::array<FShaderMatrix4, 4>;
static_assert(sizeof(FProjections) == 16 * 16);

struct FRange
{
    std::uint32_t First, Count, Levels;
};

MAHO_BEGIN_PASS_PARAMETERS(FDepthInputs)
    MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_VERTEX_BUFFER(0, Vertices)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_UNIFORM_BUFFER(ShadowMatrices, 16)
MAHO_END_PASS_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FMaskedDraw)
    MAHO_SAMPLED_TEXTURE_2D(DepthMask, LinearClamp)
    MAHO_SHADER_VALUE(FShaderFloat2, MaskParams)
    FRange Range{};
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_PASS_PARAMETERS(FMaskedInputs)
    MAHO_INCLUDE_SHADER_PARAMETERS(FDepthInputs, Common)
    MAHO_DRAW_LIST(FMaskedDraw, Batches)
MAHO_END_PASS_PARAMETERS()

// FirstInstance selects a matrix for a direct draw. Each tile gets its own
// viewport and scissor so ordinary frustum clipping handles tile boundaries.
struct FOpaqueShader
{
    using FParameters = FDepthInputs;
    static constexpr std::string_view VertexSource = R"(#version 450
#include <Maho/Parameters.glsl>
layout(location = 0) in vec3 Position;
void main()
{
    int i = gl_InstanceIndex * 4;
    mat4 m = mat4(uintBitsToFloat(ShadowMatrices[i]), uintBitsToFloat(ShadowMatrices[i+1]),
                  uintBitsToFloat(ShadowMatrices[i+2]), uintBitsToFloat(ShadowMatrices[i+3]));
    gl_Position = m * vec4(Position, 1.0);
}
)";
    static constexpr std::string_view FragmentSource = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {}
)";
};

struct FMaskedShader
{
    using FParameters = FMaskedInputs;
    static constexpr std::string_view VertexSource = R"(#version 450
#include <Maho/Parameters.glsl>
layout(location = 0) in vec3 Position;
layout(location = 1) in vec2 InUV;
layout(location = 0) out vec2 UV;
void main()
{
    int i = gl_InstanceIndex * 4;
    mat4 m = mat4(uintBitsToFloat(ShadowMatrices[i]), uintBitsToFloat(ShadowMatrices[i+1]),
                  uintBitsToFloat(ShadowMatrices[i+2]), uintBitsToFloat(ShadowMatrices[i+3]));
    gl_Position = m * vec4(Position, 1.0);
    UV = InUV;
}
)";
    struct FFragment
    {
        operator std::string_view() const
        {
            static const std::string Text = "#version 450\n#include <Maho/Parameters.glsl>\n"
                + std::string(MaterialCoverage) + R"glsl(
layout(location = 0) in vec2 UV;
void main()
{
    if (!materialCovered(texture(DepthMask, UV).a * Params.MaskParams.y, Params.MaskParams.x)) discard;
}
)glsl";
            return Text;
        }
    };
    static constexpr FFragment FragmentSource{};
};

template<class S>
bool Prepare(IRDGPipelineCache& Cache, TCompiledShader<S>& Shader, TGraphicsPipeline<S>& Pipeline)
{
    if (Pipeline.IsValid()) return true;
    constexpr bool Masked = std::is_same_v<S, FMaskedShader>;
    constexpr std::array Bindings{FRHIVertexBinding{0, sizeof(FCascadeVertex), false}};
    constexpr std::array Attributes{
        FRHIVertexAttribute{0, 0, ERHIVertexFormat::Float3, offsetof(FCascadeVertex, Position)},
        FRHIVertexAttribute{1, 0, ERHIVertexFormat::Float2, offsetof(FCascadeVertex, UV)}};
    FRHIGraphicsPipelineState Raster{};
    Raster.VertexBindings = Bindings;
    Raster.VertexAttributes = std::span(Attributes).first(Masked ? 2u : 1u);
    Raster.CullMode = ERHICullMode::None;
    Raster.bDepthTest = Raster.bDepthWrite = true;
    Raster.DepthCompareOp = ERHICompareOp::Less;
    Raster.DebugName = Masked ? "CSM.Masked" : "CSM.Opaque";
    Pipeline = Cache.PrepareGraphicsPipeline(Shader, Raster);
    if (!Pipeline.IsValid()) return false;
    Shader = {};
    return true;
}

bool IsMask(const FRDGGraphView& Graph, FRDGTextureHandle Texture)
{
    const auto Desc = Graph.GetTextureDesc(Texture);
    return Desc && Detail::IsCascadeMask(*Desc);
}

bool SameBinding(const FMaskedDraw& A, const FMaskedDraw& B)
{
    return A.DepthMask == B.DepthMask && A.MaskParams == B.MaskParams;
}

// Only depth is written, with a strict less test. Restoring index order is
// safe even for overlapping triangles. Never bridge a gap or change a mask.
template<class T, class TRange, class TMatches>
void MergeRanges(std::vector<T>& Draws, TRange RangeOf, TMatches Matches)
{
    if (Draws.size() < 2) return;
    const auto ByFirst = [&](const T& A, const T& B) { return RangeOf(A).First < RangeOf(B).First; };
    if (!std::ranges::is_sorted(Draws, ByFirst)) std::ranges::sort(Draws, ByFirst);
    std::size_t Last = 0;
    for (std::size_t I = 1; I < Draws.size(); ++I)
    {
        auto& Prev = RangeOf(Draws[Last]);
        const auto& Next = RangeOf(Draws[I]);
        if (Prev.First + Prev.Count == Next.First && Prev.Levels == Next.Levels
            && Matches(Draws[Last], Draws[I]))
            Prev.Count += Next.Count;
        else
        {
            ++Last;
            if (Last != I) Draws[Last] = Draws[I];
        }
    }
    Draws.resize(Last + 1);
}

bool Collect(const FRDGGraphView& Graph, const FCascadeGeometry& Geometry,
    std::size_t Count, std::vector<FRange>& Opaque, std::vector<FMaskedDraw>& Masked)
{
    if (Geometry.Draws.empty())
        return Geometry.Vertices == FRDGBufferHandle{} && Geometry.Indices == FRDGBufferHandle{};
    if (Geometry.Vertices == Geometry.Indices || Graph.GetBufferSize(Geometry.Vertices) < sizeof(FCascadeVertex))
        return false;
    const auto Capacity = Graph.GetBufferSize(Geometry.Indices) / sizeof(std::uint32_t);
    const auto MaskCount = static_cast<std::size_t>(std::ranges::count_if(Geometry.Draws,
        [](const FCascadeDraw& Draw) { return Draw.Alpha != FRDGTextureHandle{}; }));
    Opaque.reserve(Geometry.Draws.size() - MaskCount);
    Masked.reserve(MaskCount);
    for (const auto& Draw : Geometry.Draws)
    {
        const auto End = std::uint64_t(Draw.FirstIndex) + Draw.IndexCount;
        if (!Draw.IndexCount || Draw.IndexCount % 3 || End > Capacity || End > UINT32_MAX
            || !(Draw.Cutoff >= 0 && Draw.Cutoff <= 1 && Draw.Opacity >= 0 && Draw.Opacity <= 1))
            return false;
        if (!(Draw.Levels & ((1u << Count) - 1)) || Draw.Levels > 0xf) return false;
        const FRange Range{Draw.FirstIndex, Draw.IndexCount, Draw.Levels};
        if (Draw.Alpha == FRDGTextureHandle{})
        {
            Opaque.push_back(Range);
            continue;
        }
        if ((Masked.empty() || Masked.back().DepthMask != Draw.Alpha) && !IsMask(Graph, Draw.Alpha))
            return false;
        Masked.push_back({Draw.Alpha, {Draw.Cutoff, Draw.Opacity}, Range});
    }
    MergeRanges(Opaque, [](auto& D) -> auto& { return D; }, [](const auto&, const auto&) { return true; });
    MergeRanges(Masked, [](auto& D) -> auto& { return D.Range; }, SameBinding);
    return true;
}

struct FTiles
{
    std::uint32_t Count, Size;

    void Select(FGraphicsPassContext& Cmd, std::uint32_t Level) const
    {
        const auto X = (Level % 2) * Size, Y = (Level / 2) * Size;
        Cmd.SetViewport(float(X), float(Y), float(Size), float(Size));
        Cmd.SetScissor(static_cast<std::int32_t>(X), static_cast<std::int32_t>(Y), Size, Size);
    }
};
} // namespace

const FCSMRequest* Detail::PrepareCascades(FRDGGraphView& Graph, const FShadowView& View,
    const ICascadeCasters& Casters, const FCascadeSettings& Settings, std::uint32_t Tile)
{
    struct FPacket
    {
        FProjections Matrices;
        FCascadeGeometry Geometry;
        FCSMRequest Request;

        FPacket(const FProjections& M, const FCascadeGeometry& G, const FCascadeSettings& S,
                std::uint64_t Id, std::uint32_t Resolution)
            : Matrices(M), Geometry(G),
              Request{{{}, std::span(Matrices).first(S.Distances.size()), S.Strength, S.DepthBias,
                       S.NormalOffset, S.OffsetPerLevel, S.MinimumVisibility}, &Geometry, Id, Resolution} {}
        FPacket(const FPacket&) = delete;
    };
    FProjections Matrices{};
    if (!Graph.IsValid() || Graph.HasBuildError() || Settings.Distances.empty()
        || Settings.Distances.size() > Matrices.size()) return nullptr;
    const auto Active = std::span(Matrices).first(Settings.Distances.size());
    FCascadeGeometry Geometry{};
    if (!BuildCascadeProjections({View.ViewProjection, View.Camera, View.Direction, Settings.Distances,
                                  Settings.CasterExtension, Tile, true}, Active)
        || !Casters.Import(Graph, Active, Tile, Geometry)) return nullptr;
    const auto* Packet = Graph.AllocObject<FPacket>(Matrices, Geometry, Settings, Graph.GetGraphId(), Tile);
    return Packet ? &Packet->Request : nullptr;
}

struct FCascadeDepthPasses::FState
{
    TCompiledShader<FOpaqueShader> OpaqueShader;
    TCompiledShader<FMaskedShader> MaskedShader;
    TGraphicsPipeline<FOpaqueShader> OpaquePipeline;
    TGraphicsPipeline<FMaskedShader> MaskedPipeline;
};

FCascadeDepthPasses::FCascadeDepthPasses() = default;
FCascadeDepthPasses::~FCascadeDepthPasses() = default;

bool FCascadeDepthPasses::Initialize(const FRenderContext& Ctx, std::string& Error)
{
    if (State || !Ctx.Caps || !Ctx.ShaderCompiler)
    {
        Error = "CSM requires a fresh attachment with capabilities and a shader compiler";
        return false;
    }
    if (Ctx.Caps->Raw.MaxUniformBufferRange < sizeof(FProjections)
        || Ctx.Caps->Raw.MaxPushConstantBytes < sizeof(FShaderFloat2))
    {
        Error = "Insufficient uniform or push constant range for CSM";
        return false;
    }
    auto Prepared = std::make_unique<FState>();
    Prepared->OpaqueShader = Ctx.ShaderCompiler->Compile<FOpaqueShader>(Error);
    if (!Prepared->OpaqueShader) return false;
    Prepared->MaskedShader = Ctx.ShaderCompiler->Compile<FMaskedShader>(Error);
    if (!Prepared->MaskedShader) return false;
    State = std::move(Prepared);
    return true;
}

bool FCascadeDepthPasses::Record(const FRenderFrameContext& Ctx, std::span<const FShaderMatrix4> WorldToClip,
    std::uint32_t TileResolution, const FCascadeGeometry& Geometry, FRDGTextureHandle& Out) const
{
    auto& Graph = Ctx.Builder;
    const auto Grid = FCascadeGrid::Compact(WorldToClip.size());
    if (!State || !Ctx.Caps || !Graph.IsValid() || Graph.HasBuildError()
        || !TileResolution || TileResolution > Ctx.Caps->Raw.MaxTextureDimension2D / Grid.Columns
        || TileResolution > INT32_MAX / Grid.Columns || WorldToClip.empty() || WorldToClip.size() > 4
        || !std::ranges::all_of(WorldToClip, IsValidCascadeProjection))
        return false;
    std::vector<FRange> Opaque;
    std::vector<FMaskedDraw> Masked;
    if (!Collect(Graph, Geometry, WorldToClip.size(), Opaque, Masked)
        || (!Opaque.empty() && !Prepare(Ctx.Pipelines, State->OpaqueShader, State->OpaquePipeline))
        || (!Masked.empty() && !Prepare(Ctx.Pipelines, State->MaskedShader, State->MaskedPipeline)))
        return false;

    const auto Atlas = Graph.CreateTransientTexture({Grid.Columns * TileResolution, Grid.Rows * TileResolution, 1,
        ERHIFormat::D32_SFloat, ERHITextureUsage::DepthStencilAttachment | ERHITextureUsage::Sampled, "CSM.Atlas"});
    if (!Atlas.IsValid()) return false;
    FRDGRenderTargetBindingSlots Targets{};
    Targets.DepthStencil = {Atlas, ERHILoadOp::Clear, ERHIStoreOp::Store, 1.f};
    if (Geometry.Draws.empty())
    {
        if (!Graph.AddPass("CSM.ClearAtlas", Targets,
            [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
            {
                return [](const FRDGPassContext&) {};
            })) return false;
        Out = Atlas;
        return true;
    }

    FProjections Matrices{};
    std::ranges::copy(WorldToClip, Matrices.begin());
    const auto Uniform = Graph.CreateTransientBuffer({sizeof(Matrices), ERHIBufferUsage::Uniform,
        ERHIMemoryUsage::CpuToGpu, "CSM.Matrices"}, std::as_bytes(std::span(Matrices)));
    if (!Uniform.IsValid()) return false;
    const FTiles Tiles{static_cast<std::uint32_t>(WorldToClip.size()), TileResolution};
    FDepthInputs Inputs{Targets, Geometry.Vertices, Geometry.Indices, Uniform};
    if (!Opaque.empty())
    {
        if (!Graph.AddPass("CSM.Opaque", State->OpaquePipeline, Inputs,
            [Tiles, Draws = std::move(Opaque)](FGraphicsPassContext& Cmd)
            {
                for (std::uint32_t Level = 0; Level < Tiles.Count; ++Level)
                {
                    Tiles.Select(Cmd, Level);
                    for (const auto& Draw : Draws)
                        if (Draw.Levels & (1u << Level)) Cmd.DrawIndexed(Draw.Count, 1, Draw.First, 0, Level);
                }
            })) return false;
        Inputs.RenderTargets.DepthStencil.Load = ERHILoadOp::Load;
    }
    if (!Masked.empty())
    {
        if (!Graph.AddPass("CSM.Masked", State->MaskedPipeline, FMaskedInputs{Inputs, std::move(Masked)},
            [Tiles](FGraphicsPassContext& Cmd, const FMaskedInputs& Pass)
            {
                const FMaskedDraw* Bound = nullptr;
                for (std::uint32_t Level = 0; Level < Tiles.Count; ++Level)
                {
                    Tiles.Select(Cmd, Level);
                    for (const auto& Draw : Pass.Batches)
                    {
                        if (!(Draw.Range.Levels & (1u << Level))) continue;
                        if (!Bound || !SameBinding(*Bound, Draw))
                        {
                            Cmd.BindDrawParameters(Draw);
                            Bound = &Draw;
                        }
                        Cmd.DrawIndexed(Draw.Range.Count, 1, Draw.Range.First, 0, Level);
                    }
                }
            })) return false;
    }
    Out = Atlas;
    return true;
}
} // namespace Maho::Shadow
