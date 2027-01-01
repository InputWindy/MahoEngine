// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/View.h>
#include <RDG/ShaderPass.h>
#include <RenderFramework/DispatchLimits.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace Maho::ComputeRendering
{
// Opt in on each sorted-alpha colour view. The current rigid object pivot
// is the sort point. Equal projected depths retain candidate ID order.
// This does not approximate a displaced vertex or intersecting geometry.
class FDeviceDepthOrder final : public GPUDriven::ITranslucentOrder
{
    static_assert(sizeof(GPUDriven::FCandidate)==64 && offsetof(GPUDriven::FCandidate,Draw)==32
        && offsetof(FPulledDraw,ObjectIndex)==0 && sizeof(FVertexObjectData)==144
        && offsetof(FVertexObjectData,World)==0);
    static constexpr std::uint32_t Tile=64;
    static constexpr auto Common=R"glsl(#version 460
#include <Maho/Parameters.glsl>
bool precedes(uvec2 a,uvec2 b) {
    return a.x<b.x || (a.x==b.x && a.y<b.y);
}
)glsl";

    struct FLocal
    {
        static constexpr FShaderGroupSize GroupSize{Tile,1,1};
        MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
            MAHO_READ_BUFFER(Objects)
            MAHO_READ_BUFFER(Candidates)
            MAHO_READ_BUFFER(Indices)
            MAHO_WRITE_BUFFER(Result)
            MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
            MAHO_SHADER_VALUE(std::uint32_t, Count)
        MAHO_END_SHADER_PARAMETERS()
        static inline const auto Source=std::string(Common)+R"glsl(
shared uvec2 keys[64];
void main() {
    uint i=gl_GlobalInvocationID.x;
    uint lane=gl_LocalInvocationID.x;
    uvec2 key=uvec2(~0u);
    if (i<Params.Count) {
        uint id=Indices[i];
        uint obj=Candidates[16u*id+8u]*36u+12u;
        vec3 pivot=uintBitsToFloat(uvec3(Objects[obj],Objects[obj+1u],Objects[obj+2u]));
        vec4 clip=Params.ViewProjection*vec4(pivot,1.);
        // Reverse Z. Follow the CPU convention for a pivot behind the eye.
        // Flip the sign bit for positives and complement negatives. Signed
        // zero must map to a single key. Non-projectable pivots sort last.
        float depth=clip.w>0. ? clip.z/clip.w : uintBitsToFloat(0x7f800000u);
        uint bits=depth==0. ? 0u : floatBitsToUint(depth);
        uint rank=isnan(depth) ? ~0u : ((bits&0x80000000u)!=0u ? ~bits : bits^0x80000000u);
        key=uvec2(rank,id);
    }
    // Even lanes beyond Count take every barrier. Their padding ID is
    // larger than any candidate, including those with infinite depth.
    keys[lane]=key;
    barrier();
    for (uint size=2u;size<=64u;size*=2u) {
        for (uint stride=size/2u;stride>0u;stride/=2u) {
            uint peer=lane^stride;
            if (peer>lane) {
                uvec2 a=keys[lane],b=keys[peer];
                if ((lane&size)==0u ? precedes(b,a) : precedes(a,b)) {
                    keys[lane]=b;
                    keys[peer]=a;
                }
            }
            barrier();
        }
    }
    if (i>=Params.Count) return;
    if (Params.Count<=64u) Result[i]=keys[lane].y;
    else {
        Result[2u*i]=keys[lane].x;
        Result[2u*i+1u]=keys[lane].y;
    }
}
)glsl";
    };

    // Each element finds its rank in the opposite run by binary search.
    // The unique ID in the comparison key guarantees disjoint destinations.
    struct FMerge
    {
        static constexpr FShaderGroupSize GroupSize{Tile,1,1};
        MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
            MAHO_READ_BUFFER(Keys)
            MAHO_WRITE_BUFFER(Result)
            MAHO_SHADER_VALUE(std::uint32_t, Count)
            MAHO_SHADER_VALUE(std::uint32_t, Width)
        MAHO_END_SHADER_PARAMETERS()
        static inline const auto Source=std::string(Common)+R"glsl(
uvec2 keyAt(uint i) { return uvec2(Keys[2u*i],Keys[2u*i+1u]); }
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i>=Params.Count) return;
    uint w=Params.Width;
    uint block=i/w;
    uint sibling=(block^1u)*w;
    uint lo=sibling,hi=min(sibling+w,Params.Count);
    uvec2 key=keyAt(i);
    while (lo<hi) {
        uint mid=(lo+hi)/2u;
        if (precedes(keyAt(mid),key)) lo=mid+1u;
        else hi=mid;
    }
    uint j=(block&~1u)*w+(i%w)+(lo-sibling);
    if (2u*w>=Params.Count) Result[j]=key.y;
    else {
        Result[2u*j]=key.x;
        Result[2u*j+1u]=key.y;
    }
}
)glsl";
    };
    TCompiledShader<FLocal> Local;
    TCompiledShader<FMerge> Merge;

public:
    [[nodiscard]] bool Initialize(IShaderCompiler& Compiler,std::string& Error)
    {
        Local=Compiler.Compile<FLocal>(Error);
        if (!Local) return false;
        Merge=Compiler.Compile<FMerge>(Error);
        return bool(Merge);
    }

    [[nodiscard]] bool Record(const FRenderFrameContext& C,const GPUDriven::FOrderInputs& In,
                              FRDGBufferHandle Out) const override
    {
        const auto Count=In.Count;
        if (!Local || !Merge || !C.Caps || Count>(1u<<30) || !FitsDispatch2D<FLocal>(*C.Caps,{Count,1})) return false;
        auto& Graph=C.Builder;
        const auto Bytes=std::uint64_t{Count}*8;
        const auto Temps=Count<=Tile ? 0u : Count<=2*Tile ? 1u : 2u;
        std::array<FRDGBufferHandle,2> Keys{};
        if (Temps && (Bytes>C.Caps->Raw.MaxStorageBufferRange || !C.Budget.ReserveBytes(Bytes*Temps))) return false;
        for (std::uint32_t I=0; I<Temps; ++I)
        {
            Keys[I]=Graph.CreateTransientBuffer({Bytes,ERHIBufferUsage::Storage,ERHIMemoryUsage::GpuOnly,
                I ? "Compute.DepthKeys.B" : "Compute.DepthKeys.A"});
            if (!Keys[I].IsValid()) return false;
        }
        const FLocal::FParameters Params{In.Objects,In.Candidates,In.Indices,Temps ? Keys[0] : Out,
            In.ViewProjection,Count};
        if (!Graph.AddPass("Compute.OrderDepth",C.Pipelines.GetOrCreateComputePipeline(Local),
            Params,Dispatch2D({Count,1}))) return false;
        if (!Temps) return true;
        const auto Pipeline=C.Pipelines.GetOrCreateComputePipeline(Merge);
        std::uint32_t Read=0;
        for (auto Width=Tile; Width<Count; Width*=2)
        {
            const FMerge::FParameters Step{Keys[Read],Width*2>=Count ? Out : Keys[Read^1u],Count,Width};
            if (!Graph.AddPass("Compute.MergeDepth",Pipeline,Step,Dispatch2D({Count,1}))) return false;
            Read^=1u;
        }
        return true;
    }
};
} // namespace Maho::ComputeRendering
