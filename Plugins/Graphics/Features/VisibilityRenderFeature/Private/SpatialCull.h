// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <GPUDriven/Detail/HierarchyData.h>
#include "Culling.h"

namespace Maho::GPUDriven
{
struct FBvhCull
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Nodes)
        MAHO_READ_BUFFER(Roots)
        MAHO_READ_WRITE_BUFFER(Hits)
        MAHO_SHADER_VALUE(FShaderMatrix4, Projection)
        MAHO_SHADER_VALUE(std::uint32_t, Count)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
vec3 bounds(uint i) { return uintBitsToFloat(uvec3(Nodes[i], Nodes[i+1u], Nodes[i+2u])); }
bool rejects(vec4 plane, vec3 lo, vec3 hi) {
    vec3 p = mix(lo, hi, greaterThanEqual(plane.xyz,vec3(0.0)));
    return dot(plane.xyz, p) + plane.w < -1e-5 * max(1.0, dot(abs(plane.xyz), abs(p)) + abs(plane.w));
}
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= Params.Count) return;
    mat4 t = transpose(Params.Projection);
    uint n = Roots[i], end = Nodes[n*8u + 3u];
    while (n < end) {
        uint b = n * 8u;
        vec3 lo = bounds(b), hi = bounds(b+4u);
        if (rejects(t[3] - t[0],lo,hi) || rejects(t[3] + t[0],lo,hi)
         || rejects(t[3] - t[1],lo,hi) || rejects(t[3] + t[1],lo,hi)
         || rejects(t[3] - t[2],lo,hi) || rejects(t[2],lo,hi)) {
            n = Nodes[b+3u];
            continue;
        }
        uint first = Nodes[b+7u];
        if (first != 0xffffffffu) Hits[first] = 1u;
        ++n;
    }
}
)glsl";
};

inline bool RecordHierarchy(const FRenderFrameContext& Context, const FView& View, FOutput& Output,
    FRDGBufferHandle Nodes, FRDGBufferHandle RootBuffer,
    const TCompiledShader<FBvhCull>& Cull, const TCompiledShader<FClearCounts>& Clear, ERDGPassFlags Flags)
{
    if (!View.Hierarchy) return true;
    const auto& H = *View.Hierarchy;
    if (H.Scene != View.Scene || H.Roots.empty()) return false;
    auto& Graph = Context.Builder;
    const auto N = static_cast<std::uint32_t>(H.Scene->Candidates.size());
    const auto Roots = static_cast<std::uint32_t>(H.Roots.size());
    Output.HierarchyMask = Graph.CreateTransientBuffer({std::uint64_t{N} * 4,
        ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::GpuOnly, "GPUDriven.HierarchyMask"});
    return Graph.AddPass("GPUDriven.ResetBVH", Context.Pipelines.GetOrCreateComputePipeline(Clear),
        FClearCounts::FParameters{Output.HierarchyMask,N}, Dispatch2D({N,1}), Flags)
        && Graph.AddPass("GPUDriven.BvhCull", Context.Pipelines.GetOrCreateComputePipeline(Cull),
            FBvhCull::FParameters{Nodes,RootBuffer,
                Output.HierarchyMask,View.ViewProjection,Roots}, Dispatch2D({Roots,1}), Flags);
}
} // namespace Maho::GPUDriven
