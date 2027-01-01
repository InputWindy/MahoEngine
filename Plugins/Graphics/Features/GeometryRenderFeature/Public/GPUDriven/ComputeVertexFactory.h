// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/GeometryOperation.h>
#include <Material/MaterialTemplates.h>
#include <Material/VertexFactories/Quantized.h>
#include <RenderFramework/DispatchLimits.h>
#include <algorithm>

namespace Maho::GPUDriven
{
// A storage-pulling factory can materialize a range once before all views,
// independently of the VF used for final raster and triangle reconstruction.
// Its GetVertexFactoryOutput(localVertex,0) returns a finite basis, UV0 and
// position in the mesh's declared decode domain (object transform follows).
// UVs must fit binary16. Normals must have finite, nonzero L1 length.
// Additional vertex channels, other ranges and the domain table survive.
// Geometry changes without a rigid correspondence must reject motion history.
template<class TInputs>
struct TComputeVertexFactory
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(SourceGeometry)
        MAHO_WRITE_BUFFER(TargetGeometry)
        MAHO_SHADER_VALUE(std::uint32_t, GeometryFirst)
        MAHO_SHADER_VALUE(std::uint32_t, GeometryCount)
        MAHO_SHADER_VALUE(std::uint32_t, GeometryCapacity)
        MAHO_SHADER_VALUE(std::uint32_t, GeometryWords)
        MAHO_INCLUDE_SHADER_PARAMETERS(TInputs, Inputs)
    MAHO_END_SHADER_PARAMETERS()

    using FSourceInputs = std::string_view;
    using FProgram = TCompiledShader<TComputeVertexFactory>;

    // Preserve the physical VF ABI. Material service and simulation code need
    // not know the storage layout of a project factory's input parameters.
    static FProgram Compile(const IShaderCompiler& Compiler, const IMaterialVertexFactory& Factory,
                            std::string& Error)
    {
        FVertexInputLayout Layout;
        Factory.GetVertexInputLayout(Layout);
        if (!Layout.Bindings.empty() || !Layout.Attributes.empty()
            || !std::ranges::equal(Factory.GetParameterFields(), GetShaderFields<TInputs>()))
        {
            Error = "Geometry generation requires a pulling VF with matching shader parameters";
            return {};
        }
        std::string Code;
        FMaterialEmitContext Context{};
        Context.VertexFactory = &Factory;
        Factory.EmitGlsl(EShaderStageType::Compute, Context, Code);
        if (Code.empty())
        {
            Error = "Vertex factory does not support compute generation";
            return {};
        }
        return Compiler.CompileCompute<TComputeVertexFactory>(Code, Error);
    }

    static bool Record(const FRenderFrameContext& Ctx, const FProgram& Program, const TInputs& Inputs,
                       const FGeometryStreams& In, const FGeometryStreams& Out,
                       std::uint32_t First, std::uint32_t Count)
    {
        if (!Program || !Count || First >= In.VertexCount || Count > In.VertexCount - First
            || !Ctx.Caps || (In.VertexCount-1u)/GroupSize.X+1u > Ctx.Caps->Raw.MaxComputeWorkGroupCount[0]
            || !In.Vertices.IsValid() || !Out.Vertices.IsValid() || Out.Vertices == In.Vertices) return false;
        const auto Bytes = Ctx.Builder.GetBufferSize(In.Vertices);
        if (!Bytes || Bytes % 4 || Bytes / 4 > UINT32_MAX || Ctx.Builder.GetBufferSize(Out.Vertices) != Bytes)
            return false;
        const FParameters Params{In.Vertices, Out.Vertices, First, Count, In.VertexCount,
            static_cast<std::uint32_t>(Bytes / 4), Inputs};
        return Ctx.Builder.AddPass("GPUDriven.ComputeVertexFactory",
            Ctx.Pipelines.GetOrCreateComputePipeline(Program), Params, Dispatch2D({In.VertexCount,1}));
    }

    static std::string BuildSource(FSourceInputs Factory)
    {
        std::string Shader = "#version 460\n#include <Maho/Parameters.glsl>\n";
        Shader += Factory;
        Shader += R"glsl(
void main() {
    uint i = gl_GlobalInvocationID.x;
    uint n = Params.GeometryCapacity;
    if (i >= n) return;
    uint normal = SourceGeometry[0] + i;
    uint uv = SourceGeometry[1] + i;
    uint tangents = SourceGeometry[2];
    uint bounds = SourceGeometry[3];
    uint p = 4u + 2u*i;
    uint d = SourceGeometry[p+1u] >> 16u;
    // Three disjoint regions contain metadata, extra channels and domains.
    for (uint w=i; w<4u; w+=n) TargetGeometry[w] = SourceGeometry[w];
    uint end = tangents == 0u ? bounds : tangents;
    for (uint w=uv+n; w<end; w+=n) TargetGeometry[w] = SourceGeometry[w];
    for (uint w=bounds+i; w<Params.GeometryWords; w+=n) TargetGeometry[w] = SourceGeometry[w];
    uint t = tangents + i*4u;
    if (i < Params.GeometryFirst || i-Params.GeometryFirst >= Params.GeometryCount) {
        TargetGeometry[p] = SourceGeometry[p];
        TargetGeometry[p+1u] = SourceGeometry[p+1u];
        TargetGeometry[normal] = SourceGeometry[normal];
        TargetGeometry[uv] = SourceGeometry[uv];
        if (tangents != 0u)
            for (uint k=0u;k<4u;++k) TargetGeometry[t+k] = SourceGeometry[t+k];
        return;
    }
    FVertexFactoryOutput v = GetVertexFactoryOutput(i-Params.GeometryFirst,0u);
    uint b = bounds + d*6u;
    vec3 unit;
    for (uint k=0u;k<3u;++k) {
        float base = uintBitsToFloat(SourceGeometry[b+k]);
        float size = uintBitsToFloat(SourceGeometry[b+3u+k]);
        unit[k] = size > 0.0 ? (v.WorldPosition[k]-base)/size : 0.0;
    }
    TargetGeometry[p] = packUnorm2x16(unit.xy);
    TargetGeometry[p+1u] = (d<<16u) | packUnorm2x16(vec2(unit.z,0));
    vec3 a = v.WorldNormal / dot(abs(v.WorldNormal),vec3(1));
    if (a.z < 0.0) a.xy = (1.0-abs(a.yx))*mix(vec2(-1),vec2(1),greaterThanEqual(a.xy,vec2(0)));
    TargetGeometry[normal] = packSnorm2x16(a.xy);
    TargetGeometry[uv] = packHalf2x16(v.UV0);
    if (tangents != 0u)
        for (uint k=0u;k<4u;++k) TargetGeometry[t+k] = floatBitsToUint(v.WorldTangent[k]);
}
)glsl";
        return Shader;
    }
};
} // namespace Maho::GPUDriven
