// Copyright (c) 2026 Maho Engine contributors.
#include <ShadowRenderFeature/CSM.h>
#include <ShadowRenderFeature/CascadeProjection.h>
#include "CascadeProjection.h"

#include <RenderFramework/IRenderFeature.h>
#include <Material/SurfaceDependencies.h>
#include <Material/SurfaceProgram.h>

#include <algorithm>
#include <array>
#include <cmath>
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

MAHO_BEGIN_SHADER_PARAMETERS(FAnimatedValues)
    MAHO_SHADER_VALUE(std::uint32_t, Program)
    MAHO_SHADER_VALUE(float, MaterialTime)
    MAHO_SHADER_VALUE(FShaderFloat2, MaskParams)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FAnimatedSolid)
    MAHO_INCLUDE_SHADER_PARAMETERS(FAnimatedValues, Values)
    MAHO_SHADER_VALUE(std::uint32_t, MaterialBase)
    FRange Range{};
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FAnimatedMask)
    MAHO_INCLUDE_SHADER_PARAMETERS(FAnimatedValues, Values)
    MAHO_SHADER_VALUE(FShaderFloat4, UVScaleOffset)
    MAHO_SAMPLED_TEXTURE_2D(DepthMask, LinearClamp)
    MAHO_SHADER_VALUE(std::uint32_t, MaterialBase)
    FRange Range{};
MAHO_END_SHADER_PARAMETERS()

template<class TDraw>
MAHO_BEGIN_PASS_PARAMETERS(TBatchedInputs)
    MAHO_INCLUDE_SHADER_PARAMETERS(FDepthInputs, Common)
    MAHO_DRAW_LIST(TDraw, Batches)
MAHO_END_PASS_PARAMETERS()

template<class TDraw>
MAHO_BEGIN_PASS_PARAMETERS(TAnimatedInputs)
    MAHO_INCLUDE_SHADER_PARAMETERS(FDepthInputs, Common)
    MAHO_READ_BUFFER(SilhouetteInputs)
    MAHO_TEXTURE_READS(Textures)
    MAHO_DRAW_LIST(TDraw, Batches)
MAHO_END_PASS_PARAMETERS()

struct FSilhouetteSource
{
    const FSilhouetteLayout& Columns;
    std::string Library;
};

template<class TDraw>
struct TAnimatedShader
{
    using FParameters = TAnimatedInputs<TDraw>;
    using FSourceInputs = FSilhouetteSource;
    static bool UsesBindless(const FSourceInputs& Source) noexcept { return Source.Columns.Inputs.Textures != 0; }
    static std::string BuildVertex(const FSourceInputs& Source)
    {
        return "#version 450\n#include <Maho/Parameters.glsl>\n" + Source.Library
            + Detail::SilhouetteStage(Source.Columns, true, "SilhouetteInputs", 1)
            + "#define SHADOW_VERTEX_WORDS " + std::to_string(Source.Columns.VertexWords()) + "u\n" + R"glsl(
layout(location = 0) in vec3 Position;
layout(location = 1) in vec2 InUV;
layout(location = 0) out vec2 UV;
void main() {
    int i = gl_InstanceIndex * 4;
    mat4 m = mat4(uintBitsToFloat(ShadowMatrices[i]), uintBitsToFloat(ShadowMatrices[i+1]),
                  uintBitsToFloat(ShadowMatrices[i+2]), uintBitsToFloat(ShadowMatrices[i+3]));
    shadowInputs(InUV, uint(gl_VertexIndex)*SHADOW_VERTEX_WORDS, Params.MaterialBase);
    vec3 world = Position;
    if ((Params.Program & 0x80000000u) == 0u)
        world = materialPosition(Params.Program, Position, InUV, Params.MaterialTime);
    gl_Position = m * vec4(world, 1.0);
    UV = InUV;
}
)glsl";
    }
    static std::string BuildFragment(const FSourceInputs& Source)
    {
        std::string Header = "#version 450\n#include <Maho/Parameters.glsl>\n";
        if constexpr (std::same_as<TDraw, FAnimatedMask>) Header += "#define ANIMATED_MASK\n";
        Header += MaterialCoverage;
        return Header + Source.Library + Detail::SilhouetteStage(Source.Columns, false, "SilhouetteInputs", 1)
            + R"glsl(
layout(location = 0) in vec2 UV;
void main() {
    float alpha = Params.MaskParams.y;
#ifdef ANIMATED_MASK
    alpha *= texture(DepthMask, materialUV(UV, Params.UVScaleOffset)).a;
#endif
    shadowInputs(UV, 0u, Params.MaterialBase);
    alpha = materialOpacity(Params.Program & 0x7fffffffu, alpha, UV, Params.MaterialTime);
    if (!materialCovered(alpha, Params.MaskParams.x)) discard;
}
)glsl";
    }
};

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
    using FParameters = TBatchedInputs<FMaskedDraw>;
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
    constexpr bool Opaque = std::is_same_v<S, FOpaqueShader>;
    constexpr std::array Bindings{FRHIVertexBinding{0, sizeof(FCascadeVertex), false}};
    constexpr std::array Attributes{
        FRHIVertexAttribute{0, 0, ERHIVertexFormat::Float3, offsetof(FCascadeVertex, Position)},
        FRHIVertexAttribute{1, 0, ERHIVertexFormat::Float2, offsetof(FCascadeVertex, UV)}};
    FRHIGraphicsPipelineState Raster{};
    Raster.VertexBindings = Bindings;
    Raster.VertexAttributes = std::span(Attributes).first(Opaque ? 1u : 2u);
    Raster.CullMode = ERHICullMode::None;
    Raster.bDepthTest = Raster.bDepthWrite = true;
    Raster.DepthCompareOp = ERHICompareOp::Less;
    Raster.DebugName = Opaque ? "CSM.Opaque" : std::is_same_v<S, FMaskedShader> ? "CSM.Masked" : "CSM.Silhouette";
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

template<class TDraw>
bool SameBinding(const TDraw& A, const TDraw& B)
{
    if constexpr (std::same_as<TDraw, FMaskedDraw>)
        return A.DepthMask == B.DepthMask && A.MaskParams == B.MaskParams;
    else
    {
        if constexpr (std::same_as<TDraw, FAnimatedMask>)
            if (A.DepthMask != B.DepthMask || A.UVScaleOffset != B.UVScaleOffset) return false;
        return A.Values.Program == B.Values.Program && A.Values.MaskParams == B.Values.MaskParams
            && A.MaterialBase == B.MaterialBase;
    }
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

bool Collect(const FRDGGraphView& Graph, const FCascadeGeometry& Geometry, const FSilhouetteLayout& Columns,
    std::size_t Count, std::vector<FRange>& Opaque, std::vector<FMaskedDraw>& Masked,
    std::vector<FAnimatedSolid>& Animated, std::vector<FAnimatedMask>& Textured, float Time)
{
    if (Geometry.Draws.empty())
        return Geometry.Vertices == FRDGBufferHandle{} && Geometry.Indices == FRDGBufferHandle{}
            && Geometry.ProgramInputs == FRDGBufferHandle{} && Geometry.Textures.empty() && !Geometry.ProgramVertexCount;
    if (Geometry.Vertices == Geometry.Indices || Graph.GetBufferSize(Geometry.Vertices) < sizeof(FCascadeVertex))
        return false;
    const auto Capacity = Graph.GetBufferSize(Geometry.Indices) / sizeof(std::uint32_t);
    const auto Vertices = Geometry.ProgramVertexCount;
    if (Vertices > Graph.GetBufferSize(Geometry.Vertices) / sizeof(FCascadeVertex)
        || bool(Vertices) != bool(Geometry.Silhouettes && Columns.VertexWords())) return false;
    const auto Words = Geometry.ProgramInputs.IsValid() ? Graph.GetBufferSize(Geometry.ProgramInputs)/4 : 0ull;
    if (Geometry.ProgramInputs.IsValid() && (Geometry.ProgramInputs == Geometry.Vertices
        || Geometry.ProgramInputs == Geometry.Indices || !Geometry.Silhouettes || !Columns.Extended()))
        return false;
    if (!Geometry.Textures.empty() && (!Geometry.Silhouettes || !Columns.Inputs.Textures)) return false;
    for (const auto Texture : Geometry.Textures)
    {
        const auto Desc = Graph.GetTextureDesc(Texture);
        if (!Desc || !Detail::IsSilhouetteImage(*Desc)) return false;
    }
    std::size_t SolidCount = 0, MaskCount = 0, AnimatedCount = 0, TexturedCount = 0;
    for (const auto& Draw : Geometry.Draws)
    {
        const bool Texture = Draw.Alpha != FRDGTextureHandle{};
        if (Draw.Program) ++(Texture ? TexturedCount : AnimatedCount);
        else ++(Texture ? MaskCount : SolidCount);
    }
    Opaque.reserve(SolidCount);
    Masked.reserve(MaskCount);
    Animated.reserve(AnimatedCount);
    Textured.reserve(TexturedCount);
    for (const auto& Draw : Geometry.Draws)
    {
        const auto End = std::uint64_t(Draw.FirstIndex) + Draw.IndexCount;
        if (!Draw.IndexCount || Draw.IndexCount % 3 || End > Capacity || End > UINT32_MAX
            || !(Draw.Cutoff >= 0 && Draw.Cutoff <= 1 && Draw.Opacity >= 0 && Draw.Opacity <= 1))
            return false;
        if (!(Draw.Levels & ((1u << Count) - 1)) || Draw.Levels > 0xf) return false;
        const FRange Range{Draw.FirstIndex, Draw.IndexCount, Draw.Levels};
        if (Draw.Program)
        {
            if (!Geometry.Silhouettes || Draw.Program > Geometry.Silhouettes->Programs.size()
                || (!Columns.MaterialWords() && Draw.InputRow)
                || !Columns.Fits(Vertices, std::uint64_t{Draw.InputRow} + 1, Words)) return false;
            if (Columns.Inputs.Textures && Geometry.Textures.empty())
            {
                const auto Inputs = GetMaterialSilhouetteDependencies(Geometry.Silhouettes->Programs[Draw.Program-1],
                    Draw.bVertexDisplacement ? ESurfaceOutput::Silhouette : ESurfaceOutput::Coverage);
                if (!Inputs || Inputs->Inputs.Textures) return false;
            }
            const auto Base = static_cast<std::uint32_t>(Vertices * Columns.VertexWords()
                                                       + Draw.InputRow * Columns.MaterialWords());
            // FMaterialSilhouettes uses one-based IDs up to INT32_MAX.
            const auto Program = Draw.Program | (Draw.bVertexDisplacement ? 0u : 0x80000000u);
            const FAnimatedValues Values{Program, Time, {Draw.Cutoff,Draw.Opacity}};
            if (Draw.Alpha == FRDGTextureHandle{}) Animated.push_back({Values,Base,Range});
            else
            {
                if (((Textured.empty() || Textured.back().DepthMask != Draw.Alpha) && !IsMask(Graph, Draw.Alpha))
                    || !std::ranges::all_of(Draw.UVScaleOffset, [](float F){ return std::isfinite(F); })) return false;
                Textured.push_back({Values,Draw.UVScaleOffset,Draw.Alpha,Base,Range});
            }
            continue;
        }
        if (Draw.InputRow) return false;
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
    const auto RangeOf = [](auto& D) -> auto& { return D.Range; };
    MergeRanges(Masked, RangeOf, SameBinding<FMaskedDraw>);
    MergeRanges(Animated, RangeOf, SameBinding<FAnimatedSolid>);
    MergeRanges(Textured, RangeOf, SameBinding<FAnimatedMask>);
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

template<class S, class D>
bool RecordBatches(const FRenderFrameContext& Ctx, FTiles Tiles, FDepthInputs& Inputs,
                   const FCascadeGeometry& Geometry, TCompiledShader<S>& Shader, TGraphicsPipeline<S>& Pipeline,
                   std::vector<D>& Draws)
{
    if (Draws.empty()) return true;
    constexpr auto Name = std::same_as<D, FMaskedDraw> ? "CSM.Masked" : "CSM.Silhouette";
    typename S::FParameters Parameters{};
    Parameters.Common = Inputs;
    Parameters.Batches = std::move(Draws);
    if constexpr (!std::same_as<D, FMaskedDraw>)
    {
        Parameters.SilhouetteInputs = Geometry.ProgramInputs;
        Parameters.Textures.assign(Geometry.Textures.begin(), Geometry.Textures.end());
    }
    if (!Prepare(Ctx.Pipelines, Shader, Pipeline)
        || !Ctx.Builder.AddPass(Name, Pipeline, std::move(Parameters),
            [Tiles](FGraphicsPassContext& Cmd, const typename S::FParameters& Pass)
            {
                const D* Bound = nullptr;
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
    Inputs.RenderTargets.DepthStencil.Load = ERHILoadOp::Load;
    return true;
}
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
                std::uint64_t Id, std::uint32_t Resolution, float Time)
            : Matrices(M), Geometry(G),
              Request{{{}, std::span(Matrices).first(S.Distances.size()), S.Strength, S.DepthBias,
                       S.NormalOffset, S.OffsetPerLevel, S.MinimumVisibility}, &Geometry, Id, Resolution, Time} {}
        FPacket(const FPacket&) = delete;
    };
    FProjections Matrices{};
    if (!Graph.IsValid() || Graph.HasBuildError() || !std::isfinite(View.MaterialTime) || Settings.Distances.empty()
        || Settings.Distances.size() > Matrices.size()) return nullptr;
    const auto Active = std::span(Matrices).first(Settings.Distances.size());
    FCascadeGeometry Geometry{};
    if (!BuildCascadeProjections({View.ViewProjection, View.Camera, View.Direction, Settings.Distances,
                                  Settings.CasterExtension, Tile, true}, Active)
        || !Casters.Import(Graph, Active, Tile, Geometry)) return nullptr;
    const auto* Packet = Graph.AllocObject<FPacket>(Matrices, Geometry, Settings, Graph.GetGraphId(), Tile, View.MaterialTime);
    return Packet ? &Packet->Request : nullptr;
}

struct FCascadeDepthPasses::FState
{
    TCompiledShader<FOpaqueShader> OpaqueShader;
    TCompiledShader<FMaskedShader> MaskedShader;
    TGraphicsPipeline<FOpaqueShader> OpaquePipeline;
    TGraphicsPipeline<FMaskedShader> MaskedPipeline;
    FMaterialSilhouettes Silhouettes;
    FSilhouetteLayout Columns;
    TCompiledShader<TAnimatedShader<FAnimatedSolid>> Solid;
    TCompiledShader<TAnimatedShader<FAnimatedMask>> Textured;
    TGraphicsPipeline<TAnimatedShader<FAnimatedSolid>> SolidPipeline;
    TGraphicsPipeline<TAnimatedShader<FAnimatedMask>> TexturedPipeline;
};

FCascadeDepthPasses::FCascadeDepthPasses() = default;
FCascadeDepthPasses::~FCascadeDepthPasses() = default;

bool FCascadeDepthPasses::Initialize(const FRenderContext& Ctx, std::string& Error,
                                    const FMaterialSilhouettes& Programs)
{
    if (State || !Ctx.Caps || !Ctx.ShaderCompiler)
    {
        Error = "CSM requires a fresh attachment with capabilities and a shader compiler";
        return false;
    }
    if (Ctx.Caps->Raw.MaxUniformBufferRange < sizeof(FProjections)
        || Ctx.Caps->Raw.MaxPushConstantBytes < (Programs.Programs.empty() ? sizeof(FShaderFloat2) : SilhouettePushBytes))
    {
        Error = "Insufficient uniform or push constant range for CSM";
        return false;
    }
    auto Prepared = std::make_unique<FState>();
    if (!Programs.IsValid())
    {
        Error = "Invalid CSM silhouette program table";
        return false;
    }
    if (!Programs.Programs.empty())
    {
        Prepared->Columns = FSilhouetteLayout(Programs);
        if (Prepared->Columns.Inputs.Textures && !Ctx.Caps->bBindlessActive)
        {
            Error = "CSM silhouette samples require active bindless textures";
            return false;
        }
        const FSilhouetteSource Library{Prepared->Columns, Programs.Glsl({}, Prepared->Columns.Usage.Glsl())};
        Prepared->Solid = Ctx.ShaderCompiler->CompileGraphics<TAnimatedShader<FAnimatedSolid>>(Library, Error);
        if (!Prepared->Solid) return false;
        Prepared->Textured = Ctx.ShaderCompiler->CompileGraphics<TAnimatedShader<FAnimatedMask>>(Library, Error);
        if (!Prepared->Textured) return false;
        Prepared->Silhouettes = Programs;
    }
    Prepared->OpaqueShader = Ctx.ShaderCompiler->Compile<FOpaqueShader>(Error);
    if (!Prepared->OpaqueShader) return false;
    Prepared->MaskedShader = Ctx.ShaderCompiler->Compile<FMaskedShader>(Error);
    if (!Prepared->MaskedShader) return false;
    State = std::move(Prepared);
    return true;
}

bool FCascadeDepthPasses::Record(const FRenderFrameContext& Ctx, std::span<const FShaderMatrix4> WorldToClip,
    std::uint32_t TileResolution, const FCascadeGeometry& Geometry, FRDGTextureHandle& Out, float MaterialTime) const
{
    auto& Graph = Ctx.Builder;
    const auto Grid = FCascadeGrid::Compact(WorldToClip.size());
    if (!State || !Ctx.Caps || !Graph.IsValid() || Graph.HasBuildError() || !std::isfinite(MaterialTime)
        || (Geometry.Silhouettes && *Geometry.Silhouettes != State->Silhouettes)
        || !TileResolution || TileResolution > Ctx.Caps->Raw.MaxTextureDimension2D / Grid.Columns
        || TileResolution > INT32_MAX / Grid.Columns || WorldToClip.empty() || WorldToClip.size() > 4
        || !std::ranges::all_of(WorldToClip, IsValidCascadeProjection))
        return false;
    std::vector<FRange> Opaque;
    std::vector<FMaskedDraw> Masked;
    std::vector<FAnimatedSolid> Animated;
    std::vector<FAnimatedMask> Textured;
    if (!Collect(Graph, Geometry, State->Columns, WorldToClip.size(), Opaque, Masked, Animated, Textured, MaterialTime)
        || (!Opaque.empty() && !Prepare(Ctx.Pipelines, State->OpaqueShader, State->OpaquePipeline)))
        return false;

    const std::uint64_t Texels = std::uint64_t{Grid.Columns} * Grid.Rows * TileResolution * TileResolution;
    if (!Ctx.Budget.ReserveBytes(Texels * sizeof(float))) return false;
    Ctx.Budget.Charge(Texels);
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
    if (!RecordBatches(Ctx, Tiles, Inputs, Geometry, State->MaskedShader, State->MaskedPipeline, Masked)
        || !RecordBatches(Ctx, Tiles, Inputs, Geometry, State->Solid, State->SolidPipeline, Animated)
        || !RecordBatches(Ctx, Tiles, Inputs, Geometry, State->Textured, State->TexturedPipeline, Textured)) return false;
    Out = Atlas;
    return true;
}
} // namespace Maho::Shadow
