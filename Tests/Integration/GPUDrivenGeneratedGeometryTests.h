// Copyright (c) 2026 Maho Engine contributors.
#pragma once

namespace GeneratedGeometry
{
// Two project-owned factories. A particle provides center and half size.
// A stroke supplies a sequence of control points with half widths and U.
// The same segment kernel consumes either layout without knowing its VF.
MAHO_BEGIN_SHADER_PARAMETERS(FShapeInputs)
    MAHO_READ_BUFFER(Shape)
MAHO_END_SHADER_PARAMETERS()
using FBake = TComputeVertexFactory<FShapeInputs>;

struct FCard final : TStandardVertexFactory<FCard,FShapeInputs>
{
    static constexpr bool SupportsCompute = true;
    static constexpr std::string_view Name = "Test.Card";
    static constexpr auto Source = R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint i, uint instance) {
    vec2 uv = vec2(i>>1u,i&1u);
    vec4 a = uintBitsToFloat(uvec4(Shape[0],Shape[1],Shape[2],Shape[3]));
    vec3 p = vec3(a.xy + (2.0*uv-1.0)*a.zw,0);
    return FVertexFactoryOutput(p,p,vec3(0,0,1),vec4(0,1,0,-1),uv,0u);
}
)glsl";
};
struct FStroke final : TStandardVertexFactory<FStroke,FShapeInputs>
{
    static constexpr bool SupportsCompute = true;
    static constexpr std::string_view Name = "Test.Stroke";
    static constexpr auto Source = R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint i, uint instance) {
    uint j = (i>>1u)*4u;
    vec4 a = uintBitsToFloat(uvec4(Shape[j],Shape[j+1u],Shape[j+2u],Shape[j+3u]));
    vec2 uv = vec2(a.w,i&1u);
    vec3 p = vec3(a.x,a.y + (2.0*uv.y-1.0)*a.z,0);
    return FVertexFactoryOutput(p,p,vec3(0,0,1),vec4(0,1,0,-1),uv,0u);
}
)glsl";
};

struct FSegments
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Base)
        MAHO_WRITE_BUFFER(Rows)
        MAHO_WRITE_BUFFER(Elements)
        MAHO_SHADER_VALUE(std::uint32_t, Count)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i=gl_GlobalInvocationID.x;
    const uint corners[6]=uint[6](0,2,3,0,3,1);
    if (i<12u) Elements[i] = i < 6u*Params.Count ? 2u*(i/6u)+corners[i%6u] : 0u;
    if (i<16u) Rows[i] = i==12u ? Params.Count*6u : Base[i];
}
)glsl";
};

struct FExpand final : IGeometryOperation
{
    FBake::FProgram Card, Stroke;
    TCompiledShader<FSegments> Segments;
    std::uint32_t Count=1;
    mutable unsigned Declarations=0;
    void Initialize(FRenderer& Renderer)
    {
        auto& M = *Renderer.GetMaterial();
        const auto& C = *Renderer.GetShaderCompiler();
        std::string Error;
        const auto Prepare = [&](const IMaterialVertexFactory& VF)
        {
            EXPECT(M.RegisterVertexFactory(&VF));
            const auto* Registered = M.FindVertexFactory(VF.GetName());
            EXPECT(Registered == &VF);
            auto Result = FBake::Compile(C,*Registered,Error);
            EXPECT(M.UnregisterVertexFactory(VF.GetName()));
            if (!Result) std::fprintf(stderr,"Compute VF failed: %s\n",Error.c_str());
            EXPECT(Result);
            return Result;
        };
        static const FCard CardVF;
        static const FStroke StrokeVF;
        Card=Prepare(CardVF);
        Stroke=Prepare(StrokeVF);
        Segments=C.Compile<FSegments>(Error);
        EXPECT(Segments);
        EXPECT(!FBake::Compile(C,FQuantizedGPUSceneFactory{},Error) && !Error.empty());
    }
    EGeometryStream Outputs() const noexcept override
    {
        return EGeometryStream::Vertices | EGeometryStream::Indices | EGeometryStream::Candidates;
    }
    bool PreservesBounds() const noexcept override { return true; }
    bool Record(const FRenderFrameContext& Ctx, const FGeometryStreams& In, const FGeometryStreams& Out) const override
    {
        ++Declarations;
        if (In.CandidateCount!=1 || In.VertexCount!=6 || In.IndexCount!=12 || !Count || Count>2) return false;
        constexpr std::array<FShaderFloat4,3> Points{{{-.375f,0,.375f,0},{0,0,.375f,.5f},{.375f,0,.375f,1}}};
        constexpr FShaderFloat4 Particle{0,0,.375f,.375f};
        const auto Input=Count==1 ? std::span<const FShaderFloat4>(&Particle,1) : std::span<const FShaderFloat4>(Points);
        const auto Data=Ctx.Builder.CreateTransientBuffer({Input.size_bytes(),ERHIBufferUsage::Storage,
            ERHIMemoryUsage::CpuToGpu,"Test.Shape"},std::as_bytes(Input));
        return Data.IsValid() && FBake::Record(Ctx,Count==1 ? Card : Stroke,{Data},In,Out,0,2*(Count+1))
            && Ctx.Builder.AddPass("Test.Topology",Ctx.Pipelines.GetOrCreateComputePipeline(Segments),
                FSegments::FParameters{In.Candidates,Out.Candidates,Out.Indices,Count},Dispatch2D({16,1}));
    }
};

// A capacity declaration with all triangles degenerate. The source vertices
// reserve a domain, but neither the CPU indices nor UVs can pass this test.
std::shared_ptr<const FScene> Reserve(IBackend& Backend, FAssetGuid Material, std::span<const FAssetGuid> Ids,
                                     std::span<const float> Bounds)
{
    FMeshAssetMeta Meta;
    Meta.BoundsMin[0]=Meta.BoundsMin[1]=-.375f;
    Meta.BoundsMax[0]=Meta.BoundsMax[1]=.375f;
    Meta.BoundingRadius=.54f;
    Meta.MaterialSlots={{"Surface",Material}};
    Meta.Lods={{0,6,12,0,1.f,{{0,12,0}}}};
    auto Lod=MakeMesh<FStaticMeshLodPayload>(false);
    for (auto& V:Lod.Vertices)
        for (int i=0;i<2;++i) V.Position[i]=V.Position[i]>0 ? .375f : -.375f;
    Lod.Vertices.resize(6,Lod.Vertices.front());
    Lod.Indices.assign(12,0);
    const FMeshSource Source{Mesh,0,&Meta,{&Lod,1},{}};
    FRenderProxy Item{};
    Item.Object=1;
    Item.Payload=FStaticMeshProxy{Mesh};
    Item.RelativePosition.Z=.5f;
    Item.RelativeWorldAabb={{-.375f,-.375f,.5f},{.375f,.375f,.5f}};
    Item.VisibilityMask=Dynamic;
    std::string Error;
    auto Scene=Backend.Build({Publish({&Item,1}),{&Source,1},{},{},{},Ids,Bounds},Error);
    if (!Scene) std::fprintf(stderr,"Generated capacity: %s\n",Error.c_str());
    EXPECT(Scene);
    return Scene;
}
} // namespace GeneratedGeometry
