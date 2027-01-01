// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "Inspect.h"
#include <ComputeGraph/Graph.h>
#include <GPUDriven/GeometryOperation.h>
#include <GPUDriven/InstanceData.h>
#include <algorithm>

namespace GeometryCases
{
// Two synthetic markers have stable, non-dense IDs. Their order in the
// scene can change without affecting simulation or the material binding.
constexpr std::array Ids{Gameplay::FMeshInstanceId{91,3},Gameplay::FMeshInstanceId{7,8}};
struct FMarker
{
    Gameplay::FMeshInstanceId Id;
    float X;
    FShaderFloat4 Attributes;
};
using FWorld=std::array<FMarker,2>;

struct FQuad
{
    std::array<FShaderFloat4,4> Corners;
    FShaderFloat4 Attributes;
};
static_assert(sizeof(FQuad)==20*sizeof(float));
struct FProjection
{
    std::shared_ptr<const FWorld> Source;
    std::array<FQuad,2> Quads;
};
using FPair=std::array<std::shared_ptr<const FProjection>,2>;

bool Sample(Compute::FContext& C)
{
    const float Travel=C.Read<float>(0);
    const FShaderFloat4 Tint=C.Read<bool>(1) ? FShaderFloat4{0,0,1,.5f} : FShaderFloat4{1,0,0,.25f};
    return C.Write(FWorld{FMarker{Ids[0],-.5f+Travel,Tint},
                          FMarker{Ids[1], .5f+Travel,{0,1,0,.75f}}});
}

bool Face(Compute::FContext& C)
{
    FProjection Projected;
    Projected.Source=C.Share<FWorld>(0);
    const bool Side=C.Read<bool>(1);
    for (unsigned I=0;I<2;++I)
    {
        auto& Quad=Projected.Quads[I];
        const auto& Item=Projected.Source->at(I);
        Quad.Attributes=Item.Attributes;
        for (unsigned K=0;K<4;++K)
        {
            const float H=(K&1) ? .25f : -.25f;
            const float V=(K&2) ? .375f : -.375f;
            Quad.Corners[K]={Item.X+H, Side ? 0.f : V, Side ? .75f-V : .75f, 1};
        }
    }
    return C.Write(std::move(Projected));
}

struct FPlan
{
    Compute::FGraph Graph;
    Compute::FPort Travel=Graph.Input<float>("Travel");
    Compute::FPort Paint=Graph.Input<bool>("Paint");
    Compute::FPort Camera=Graph.Input<bool>("Side",true);
    Compute::FPort World=Graph.Add<FWorld>("Markers",{Travel,Paint},Sample);
    Compute::FPort Output=Graph.Add<FProjection>("Face",{World,Camera},Face);

    FPlan()
    {
        std::string Error;
        Require(Graph.Compile(Error),Error);
    }
    FPair Evaluate(Compute::FInstance& Owner,bool Reverse,bool Motion,bool Cached=false,bool Repaint=false) const
    {
        Compute::FRun Run(Graph,Owner);
        Require(Run.Bind(Travel,Motion?2:1,Motion?.125f:0.f),Run.Error());
        Require(Run.Bind(Paint,Repaint?2:1,Repaint),Run.Error());
        for (unsigned K=0;K<2;++K)
        {
            const bool Side=bool(K)!=Reverse;
            const unsigned Id=Side?2:1;
            Require(Run.Bind(Camera,1,Side,Id) && Run.Require(Output,Id),Run.Error());
        }
        Require(Run.Execute(),Run.Error());
        FPair Both{Run.Get<FProjection>(Output,1),Run.Get<FProjection>(Output,2)};
        Require(Both[0] && Both[1] && Both[0]->Source==Both[1]->Source,"duplicated world computation");
        Require(Run.Stats().Executed==(Cached?0u:3u),"expected one world step and two projections or a cache hit");
        Require(Run.Commit(),Run.Error());
        return Both;
    }
};

// The simulation never stores graphics handles. A single operation per
// graph converts each set of four corners into a transform for a unit quad.
// The colour and depth passes both inherit this object stream.
struct FFaceCS
{
    static constexpr FShaderGroupSize GroupSize{2,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Original)
        MAHO_READ_BUFFER(Planes)
        MAHO_WRITE_BUFFER(Transformed)
        MAHO_SHADER_VALUE(float, Delta)
    MAHO_END_SHADER_PARAMETERS()
    static inline const std::string Source=std::string("#version 460\n#include <Maho/Parameters.glsl>\n")
        +std::string(FRigidInstanceWord::Shader)+R"glsl(
vec4 load4(uint q) {
    return uintBitsToFloat(uvec4(Planes[q],Planes[q+1],Planes[q+2],Planes[q+3]));
}
void main() {
    uint row=gl_GlobalInvocationID.x;
    uint q=row*20u;
    vec3 a=load4(q).xyz, b=load4(q+4u).xyz, c=load4(q+8u).xyz, d=load4(q+12u).xyz;
    vec3 u=(b-a)*.5, v=(c-a)*.5;
    mat4 world=mat4(vec4(u,0),vec4(v,0),vec4(normalize(cross(u,v)),0),vec4((a+b+c+d)*.25,1));
    uint base=row*36u;
    for (uint i=0u;i<16u;++i) {
        float x=world[i/4u][i%4u];
        Transformed[base+i]=floatBitsToUint(x);
        Transformed[base+16u+i]=floatBitsToUint(i==12u ? x-Params.Delta : x);
    }
    Transformed[base+32u]=Original[base+32u];
    StoreInstanceWord(Transformed,row,packUnorm4x8(load4(q+16u)));
    Transformed[base+34u]=Original[base+34u];
    Transformed[base+35u]=Original[base+35u];
}
)glsl";
};

struct FFaceOperation final : IGeometryOperation
{
    TCompiledShader<FFaceCS> Shader;
    std::array<FQuad,4> Planes{};
    unsigned Count{};
    float Delta{};
    bool Bind(const FScene& Scene,const FProjection& Projection,const FProjection* Side=nullptr)
    {
        Count=Side ? 4u : 2u;
        if (Scene.Identities.size()!=Count || (Side && Side->Source!=Projection.Source)) return false;
        unsigned Used=0;
        for (const auto& Entry : Scene.Identities)
        {
            if (Entry.Object>=Count || (Side && Entry.VisibilityMask!=1 && Entry.VisibilityMask!=2)) return false;
            const bool Lateral=Side && Entry.VisibilityMask==2;
            const auto& Set=*Projection.Source;
            auto It=std::ranges::find(Set,Entry.Instance,&FMarker::Id);
            if (It==Set.end()) return false;
            const auto Index=static_cast<unsigned>(It-Set.begin());
            Used|=1u<<(Index+(Lateral?2u:0u));
            Planes[Entry.Object]=(Lateral ? *Side : Projection).Quads[Index];
        }
        return Used==(1u<<Count)-1;
    }
    EGeometryStream Outputs() const noexcept override { return EGeometryStream::Objects; }
    bool Record(const FRenderFrameContext& C,const FGeometryStreams& In,const FGeometryStreams& Out) const override
    {
        if (!Count || In.ObjectCount!=Count || (Delta && !In.PreviousGraphId)) return false;
        const auto Bytes=std::as_bytes(std::span(Planes).first(Count));
        const auto Data=C.Builder.CreateTransientBuffer({Bytes.size(),ERHIBufferUsage::Storage,
            ERHIMemoryUsage::CpuToGpu,"GeometryCases.Corners"},Bytes);
        return C.Builder.AddPass("GeometryCases.Orient",C.Pipelines.GetOrCreateComputePipeline(Shader),
            FFaceCS::FParameters{In.Objects,Data,Out.Objects,Delta},Dispatch2D({Count,1}));
    }
};
} // namespace GeometryCases
