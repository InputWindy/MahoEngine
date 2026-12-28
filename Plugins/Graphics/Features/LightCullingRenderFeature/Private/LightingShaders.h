// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <LightCullingRenderFeature/Detail/LightGrid.h>
#include <RDG/IRDG.h>
#include <LightCullingRenderFeature/LightParameters.h>
#include <string>
#include <type_traits>

namespace Maho::GPUDriven::LightingShaders
{
struct FReset
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_WRITE_BUFFER(LightCounters)
        MAHO_SHADER_VALUE(std::uint32_t, LightCount)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i < 9u) LightCounters[i] = i == 0u ? Params.LightCount : 0u;
}
)glsl";
};

struct FClearGrid
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_WRITE_BUFFER(Cells)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i < uint(Cells.length())) Cells[i] = 0u;
}
)glsl";
};

// VP, then near plane, logarithmic slice scale, light count and padding.
struct FCluster
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(GridData, GridRows)
        MAHO_READ_BUFFER(LightTable)
        MAHO_READ_WRITE_BUFFER(Cells)
        MAHO_READ_WRITE_BUFFER(LightCounters)
    MAHO_END_SHADER_PARAMETERS()
    // Same two-word header and 32-word window per froxel. Each word is a
    // bit mask, so all 1024 lights survive overlap and order is deterministic.
    static inline const auto Source = std::string(Header) + GridSlice + R"glsl(
void assignCell(uint cell, uint light) {
    uint b = 6912u + cell*32u;
    uint slot = atomicAdd(Cells[2u*cell+1u],1u);
    if (slot==0u) {
        Cells[cell*2u]=b;
        atomicAdd(LightCounters[1],1u);
    }
    atomicOr(Cells[b+light/32u],1u << (light&31u));
    atomicAdd(LightCounters[2],1u);
    if (slot>=32u) atomicAdd(LightCounters[3],1u);
    atomicMax(LightCounters[4],slot+1u);
}
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i>=GridData[4].z) return;
    vec2 params=uintBitsToFloat(GridData[4].xy);
    uint index=i*16u;
    vec4 light=uintBitsToFloat(uvec4(LightTable[index],LightTable[index+1u],LightTable[index+2u],LightTable[index+3u]));
    float radius=1.0/light.w;
    mat4 vp=mat4(uintBitsToFloat(GridData[0]),uintBitsToFloat(GridData[1]),
                 uintBitsToFloat(GridData[2]),uintBitsToFloat(GridData[3]));
    vec4 center=vp*vec4(light.xyz,1);
    mat4 rows=transpose(vp);
    vec3 extent=radius*vec3(length(rows[0].xyz),length(rows[1].xyz),length(rows[3].xyz));
    float lo=center.w-extent.z;
    float hi=center.w+extent.z;
    if (!(hi>0.0)) return;
    // A sphere crossing the eye can cover the whole screen. For off-axis
    // projections bound all four quotient extrema of the clip-space box.
    uvec2 first=uvec2(0), last=uvec2(15,8);
    if (lo>0.0) {
        vec2 a=center.xy-extent.xy, b=center.xy+extent.xy;
        vec2 minimum=min(a/lo,a/hi), maximum=max(b/lo,b/hi);
        if (any(greaterThan(minimum,vec2(1))) || any(lessThan(maximum,vec2(-1)))) return;
        first=uvec2(clamp((0.5*minimum+0.5)*vec2(16,9),vec2(0),vec2(15,8)));
        last =uvec2(clamp((0.5*maximum+0.5)*vec2(16,9),vec2(0),vec2(15,8)));
    }
    for (uint z=sliceOf(lo,params.x,params.y);z<=sliceOf(hi,params.x,params.y);++z)
    for (uint y=first.y;y<=last.y;++y)
    for (uint x=first.x;x<=last.x;++x) assignCell((z*9u+y)*16u+x,i);
}
)glsl";
};

} // namespace Maho::GPUDriven::LightingShaders
