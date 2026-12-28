// Copyright (c) 2026 Maho Engine contributors.
#include "PageRaster.h"
#include <Material/SurfaceProgram.h>

#include <RHI/SpirVBindings.h>
#include <ShaderCompiler/GlslParameters.h>

#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::VirtualShadow::Detail
{
namespace
{
static_assert(PageSize == 128 && sizeof(FRHIDrawIndexedIndirectCommand) == 20);

MAHO_BEGIN_SHADER_PARAMETERS(FClearInputs)
    MAHO_READ_BUFFER(PageJobs)
    MAHO_SHADER_VALUE(std::uint32_t, PagesXY)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FDrawInputs)
    MAHO_READ_BUFFER(PageJobs)
    MAHO_READ_BUFFER(PageDraws)
    MAHO_READ_BUFFER(PageVertices)
    MAHO_READ_BUFFER(PageMaterials)
    MAHO_SHADER_VALUE(std::uint32_t, PagesXY)
    MAHO_SHADER_VALUE(float, MaterialTime)
    MAHO_SHADER_VALUE(std::uint32_t, MaterialCount)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_INDIRECT_BUFFER(Commands)
    MAHO_INDIRECT_BUFFER(Counters)
    MAHO_TEXTURE_READS(Textures)
MAHO_END_SHADER_PARAMETERS()

// Transform homogeneous page clip coordinates into the full atlas viewport.
// Preserve clip Z and W for perspective lights and UV interpolation.
constexpr auto Vertex = R"glsl(
out gl_PerVertex {
    vec4 gl_Position;
    float gl_ClipDistance[4];
};
layout(location=0) flat out uvec2 Tile;
#ifndef CLEAR_PAGES
layout(location=1) out vec2 UV;
layout(location=2) flat out uint Material;
vec4 columnAt(uint i) {
    return uintBitsToFloat(uvec4(PageJobs[i],PageJobs[i+1u],PageJobs[i+2u],PageJobs[i+3u]));
}
#endif
void main() {
    uint instance = uint(gl_InstanceIndex);
    uint vertex = uint(gl_VertexIndex);
    uint dim = Params.PagesXY;
#ifdef CLEAR_PAGES
    uint slot = instance;
#else
    uint slot = PageDraws[2u*instance];
    uint bindingRow = PageDraws[2u*instance+1u];
    Material = (bindingRow & 0x7fffffffu)*8u;
#endif
    Tile = uvec2(slot % dim, slot / dim);
    uint job = 17u*slot;
    if (PageJobs[job] == 0u) {
        gl_Position = vec4(2,2,2,1);
        for (int k=0;k<4;++k) gl_ClipDistance[k]=-1.;
        return;
    }
#ifdef CLEAR_PAGES
    vec2 corner = vec2((vertex << 1u) & 2u, vertex & 2u);
    vec4 p = vec4(corner*2.0-1.0,0,1);
#else
    uint i = vertex*4u;
    vec3 world = uintBitsToFloat(uvec3(PageVertices[i],PageVertices[i+1u],PageVertices[i+2u]));
    UV = unpackHalf2x16(PageVertices[i+3u]);
#ifdef ANIMATED_SILHOUETTE
    uint program = PageMaterials[Material+7u] >> 1u;
    if (program != 0u) {
        shadowInputs(UV, (8u + SHADOW_ROW_WORDS) * Params.MaterialCount + vertex * SHADOW_VERTEX_WORDS,
                     8u * Params.MaterialCount + (Material / 8u) * SHADOW_ROW_WORDS);
        if ((bindingRow & 0x80000000u) == 0u)
            world = materialPosition(program, world, UV, Params.MaterialTime);
    }
#endif
    mat4 matrix = mat4(columnAt(job+1u),columnAt(job+5u),columnAt(job+9u),columnAt(job+13u));
    vec4 p = matrix * vec4(world,1);
#endif
    // Clip in page space, before the viewport transform. Large casters
    // may otherwise shade most of the atlas once per overlapping tile.
    gl_ClipDistance[0]=p.w+p.x;
    gl_ClipDistance[1]=p.w-p.x;
    gl_ClipDistance[2]=p.w+p.y;
    gl_ClipDistance[3]=p.w-p.y;
    p.xy = (p.xy + p.w*(vec2(Tile)*2.0+1.0-float(dim))) / float(dim);
    gl_Position = p;
}
)glsl";

constexpr auto Fragment = R"glsl(
layout(location=0) flat in uvec2 Tile;
#ifndef CLEAR_PAGES
layout(location=1) in vec2 UV;
layout(location=2) flat in uint Material;
#endif
layout(location=0) out uint DepthBits;
void main() {
    // Keep a final tile ownership check for subpixel clip-plane rounding.
    if (any(notEqual(uvec2(gl_FragCoord.xy) >> 7u, Tile))) discard;
#ifdef CLEAR_PAGES
    DepthBits = 0u;
#else
    uint i = Material;
    uint flags = PageMaterials[i+7u];
    if ((flags & 1u) != 0u) {
        float alpha = uintBitsToFloat(PageMaterials[i+4u]);
        uint slot = PageMaterials[i+6u];
        if (slot != 0xffffffffu) {
#ifdef MASK_TEXTURES
            vec4 transform = uintBitsToFloat(uvec4(PageMaterials[i],PageMaterials[i+1u],
                                                   PageMaterials[i+2u],PageMaterials[i+3u]));
            vec2 uv = materialUV(UV,transform);
            alpha *= texture(uMahoBindlessTextures[nonuniformEXT(slot)], uv).a;
#else
            discard;
#endif
        }
#ifdef ANIMATED_SILHOUETTE
        if ((flags >> 1u) != 0u) {
            shadowInputs(UV, 0u, 8u * Params.MaterialCount + (Material / 8u) * SHADOW_ROW_WORDS);
            alpha = materialOpacity(flags >> 1u, alpha, UV, Params.MaterialTime);
        }
#endif
        if (!materialCovered(alpha, uintBitsToFloat(PageMaterials[i+5u]))) discard;
    }
    DepthBits = floatBitsToUint(gl_FragCoord.z);
#endif
}
)glsl";

// As in Material, all fixed slots come from the parameter declaration. Only
// the device-wide bindless table has its own shared shader ABI.
template<class P>
bool Compile(IShaderCompiler& Compiler, bool Clear, bool Bindless, FShaderProgram& Out, std::string& Error,
             const FMaterialSilhouettes* Programs = nullptr)
{
    std::string Header = "#version 460\n";
    if (Clear) Header += "#define CLEAR_PAGES\n";
    if (Bindless) Header += "#extension GL_EXT_nonuniform_qualifier : require\n#define MASK_TEXTURES\n";
    Out = {};
    Out.Format = ERHIShaderFormat::SpirV;
    Out.Layout.bUseBindless = Bindless;
    if (!GlslParameters::Emit(GetShaderFields<P>(), GlslParameters::ESlots::Fixed, Out.Layout,
                              Out.Bindings, Header, Error)) return false;
    if (Bindless)
        Header += "layout(set=" + std::to_string(SpirVBindings::BindlessSet)
            + ",binding=" + std::to_string(SpirVBindings::BindlessTexture) + ") uniform sampler2D uMahoBindlessTextures[];\n";
    std::string VS, FS;
    if (Programs)
    {
        const Shadow::FSilhouetteLayout Layout{*Programs};
        Header += "\n#define ANIMATED_SILHOUETTE\n#define SHADOW_ROW_WORDS " + std::to_string(Layout.MaterialWords())
            + "u\n#define SHADOW_VERTEX_WORDS " + std::to_string(Layout.VertexWords()) + "u\n"
            + Programs->Glsl({}, Layout.Usage.Glsl());
        VS = Shadow::Detail::SilhouetteStage(Layout, true, "PageMaterials", 3);
        FS = Shadow::Detail::SilhouetteStage(Layout, false, "PageMaterials", 3);
    }
    if (!Compiler.CompileGlslStageToSpirvWithDiagnostics(Header + VS + Vertex, EShaderStageType::Vertex,
            "VSM.PageVertex", Out.Vertex, Error)) return false;
    if (!Clear) Header += MaterialCoverage;
    return Compiler.CompileGlslStageToSpirvWithDiagnostics(Header + FS + Fragment, EShaderStageType::Fragment,
        "VSM.PageFragment", Out.Fragment, Error);
}

FRHIPipelineHandle Resolve(IRDGPipelineCache& Cache, const FShaderProgram& Program,
    const FRHIRenderTargetLayout& Targets, std::string_view Name)
{
    FRHIGraphicsPipelineDesc Desc{};
    Desc.VertexShader = FRHIShaderBytecode::FromSpirV(Program.Vertex);
    Desc.FragmentShader = FRHIShaderBytecode::FromSpirV(Program.Fragment);
    Desc.Layout = Program.Layout;
    Desc.Targets = Targets;
    Desc.DebugName = Name;
    Desc.CullMode = ERHICullMode::None;
    Desc.bDepthTest = Desc.bDepthWrite = true;
    Desc.DepthCompareOp = ERHICompareOp::GreaterOrEqual;
    return Cache.GetOrCreateGraphicsPipeline(Desc);
}
} // namespace

bool FPageRaster::Initialize(const FRenderContext& Ctx, const FMaterialSilhouettes& Programs, std::string& Error)
{
    if (!Ctx.Caps || Ctx.Caps->Raw.MaxVertexClipDistances<4)
    {
        Error = "VSM live raster requires four enabled vertex clip distances";
        return false;
    }
    if (!Ctx.ShaderCompiler || Ctx.Caps->Raw.ShaderFormat != ERHIShaderFormat::SpirV
        || Ctx.Caps->Raw.MaxPushConstantBytes < 2*sizeof(std::uint32_t) + sizeof(float))
    {
        Error = "VSM page raster requires a shader compiler, SPIR-V and a page dimension constant";
        return false;
    }
    if (!Programs.IsValid() || Programs.Programs.size() > (UINT32_MAX >> 1))
    {
        Error = "Invalid VSM silhouette program table";
        return false;
    }
    Columns = Shadow::FSilhouetteLayout(Programs);
    if (Columns.Inputs.Textures && !Ctx.Caps->bBindlessActive)
    {
        Error = "VSM silhouette samples require active bindless textures";
        return false;
    }
    auto& Compiler = *Ctx.ShaderCompiler;
    const auto CompileDraws = [&](FShaderProgram& Plain, FShaderProgram& Masked, const FMaterialSilhouettes* Table)
    {
        return ((Table && Columns.Inputs.Textures) || Compile<FDrawInputs>(Compiler, false, false, Plain, Error, Table))
            && (!Ctx.Caps->bBindlessActive || Compile<FDrawInputs>(Compiler, false, true, Masked, Error, Table));
    };
    // A provider may alternate between static and animated packets. Keep the
    // static vertex shader free of an extra material read in either case.
    return Compile<FClearInputs>(Compiler, true, false, Clear, Error)
        && CompileDraws(Solid, Textured, nullptr)
        && (Programs.Programs.empty() || CompileDraws(AnimatedSolid, AnimatedTextured, &Programs));
}

bool FPageRaster::Record(const FRenderFrameContext& Ctx, const FPageGeometry& Geometry,
    FRDGTextureHandle Atlas, bool Load, std::uint32_t PoolPagesXY, FRDGBufferHandle Jobs,
    FRDGBufferHandle Draws, FRDGBufferHandle Commands, FRDGBufferHandle Counters,
    std::uint32_t MaxCommands, float MaterialTime) const
{
    auto& G = Ctx.Builder;
    if (!Ctx.Caps || !G || !PoolPagesXY || PoolPagesXY > 1024 || Clear.Fragment.empty()) return false;
    const auto& Caps = Ctx.Caps->Raw;
    const auto Desc = G.GetTextureDesc(Atlas);
    const auto Dim = PoolPagesXY * PageSize;
    const auto Slots = PoolPagesXY * PoolPagesXY;
    if (!Desc || Desc->Format != ERHIFormat::R32_UInt || Desc->Width != Dim || Desc->Height != Dim
        || Desc->SampleCount != ERHISampleCount::Count1 || G.GetBufferSize(Jobs) < Slots*17ull*4)
        return false;
    const bool HasDraws = Geometry.ClusterCount != 0;
    const bool Bindless = !Geometry.Textures.empty() || (Geometry.Silhouettes && Columns.Inputs.Textures);
    const auto& Shader = Geometry.Silhouettes ? (Bindless ? AnimatedTextured : AnimatedSolid)
                                              : (Bindless ? Textured : Solid);
    if (HasDraws && (!Caps.bDrawIndirectCount || !Caps.bDrawIndirectFirstInstance
        || (MaxCommands > 1 && !Caps.bMultiDrawIndirect) || !MaxCommands || MaxCommands > Caps.MaxIndirectDrawCount
        || !Geometry.VertexCount || Geometry.VertexCount > UINT32_MAX/4u || !Geometry.IndexCount || !Geometry.MaterialCount
        || G.GetBufferSize(Geometry.Vertices) < Geometry.VertexCount*16ull
        || G.GetBufferSize(Geometry.Indices) < Geometry.IndexCount*4ull
        || Geometry.MaterialCount > UINT32_MAX/8u || G.GetBufferSize(Geometry.Materials) < Geometry.MaterialCount*32ull
        || Geometry.ProgramVertexCount > Geometry.VertexCount
        || bool(Geometry.ProgramVertexCount) != bool(Geometry.Silhouettes && Columns.VertexWords())
        || (Geometry.Silhouettes && !Columns.Fits(Geometry.ProgramVertexCount, Geometry.MaterialCount,
            std::min<std::uint64_t>(G.GetBufferSize(Geometry.Materials)/4, UINT32_MAX) - Geometry.MaterialCount*8ull))
        || G.GetBufferSize(Draws) < MaxCommands*8ull || G.GetBufferSize(Commands) < MaxCommands*20ull
        || G.GetBufferSize(Counters) < 4 || Shader.Fragment.empty() || (Bindless && !Ctx.Caps->bBindlessActive)))
        return false;

    for (const auto Image : Geometry.Textures)
    {
        const auto Texture = G.GetTextureDesc(Image);
        if (!Texture || !Shadow::Detail::IsSilhouetteImage(*Texture)) return false;
    }

    const auto Depth = G.CreateTransientTexture({Dim,Dim,1,Ctx.Caps->DepthFormat,
        ERHITextureUsage::DepthStencilAttachment,"VSM.PageDepth"});
    if (!Depth.IsValid()) return false;
    FRDGRenderTargetBindingSlots Targets{};
    Targets[0] = {Atlas, Load ? ERHILoadOp::Load : ERHILoadOp::DontCare, ERHIStoreOp::Store};
    Targets.DepthStencil = {Depth, ERHILoadOp::Clear, ERHIStoreOp::DontCare, 0.f};
    return G.AddPass("VSM.PhysicalPageRaster", Targets,
        [&](IRDGPassBuilder& Pass, const FRHIRenderTargetLayout& Layout) -> FRDGExecuteFn
    {
        const auto ClearPSO = Resolve(Ctx.Pipelines, Clear, Layout, "VSM.ClearDirtyPages");
        auto ClearData = G.PrepareInputs(Pass, FClearInputs{Jobs, PoolPagesXY}, Clear.Bindings, {});
        if (!ClearPSO.IsValid() || !ClearData) return {};
        FRHIPipelineHandle DrawPSO{};
        std::optional<TRDGPassInputs<FDrawInputs>> Batch;
        if (HasDraws)
        {
            DrawPSO = Resolve(Ctx.Pipelines, Shader, Layout, "VSM.PageCasters");
            FDrawInputs Inputs{Jobs, Draws, Geometry.Vertices, Geometry.Materials, PoolPagesXY, MaterialTime, Geometry.MaterialCount,
                Geometry.Indices, Commands, Counters, {}};
            Inputs.Textures.assign(Geometry.Textures.begin(), Geometry.Textures.end());
            Batch = G.PrepareInputs(Pass, std::move(Inputs), Shader.Bindings, {});
            if (!DrawPSO.IsValid() || !Batch) return {};
        }
        return [ClearPSO, ClearData = std::move(*ClearData), Slots, DrawPSO, Batch = std::move(Batch),
                Commands, Counters, MaxCommands](const FRDGPassContext& Context)
        {
            // RDG opens the full viewport and scissor once for this scope.
            auto& Cmd = Context.CommandList;
            Cmd.BindPipeline(ClearPSO);
            ClearData.Bind(Context);
            Cmd.Draw(3, Slots);
            if (!Batch) return;
            Cmd.BindPipeline(DrawPSO);
            Batch->Bind(Context);
            Cmd.DrawIndexedIndirectCount(Context.GetRHIBuffer(Commands, ERHIBufferState::IndirectRead), 0,
                Context.GetRHIBuffer(Counters, ERHIBufferState::IndirectRead), 0, MaxCommands);
        };
    }, ERDGPassFlags::NeverCull);
}
} // namespace Maho::VirtualShadow::Detail
