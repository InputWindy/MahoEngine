// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <VirtualShadowMap/VirtualShadowMap.h>
#include <VirtualShadowMap/Clipmap.h>

namespace Maho::VirtualShadow::Detail
{
// Only mip zero is addressed by the live directional path. Mark one level
// per receiver. Unlike generic light feedback no receiver masks are needed.
struct FMarkLive
{
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Depth, NearestClamp)
        MAHO_READ_BUFFER(ProjectionData)
        MAHO_READ_WRITE_BUFFER(Feedback)
        MAHO_READ_WRITE_BUFFER(Counters)
        MAHO_SHADER_VALUE(FShaderMatrix4, ClipToWorld)
        MAHO_SHADER_VALUE(std::uint32_t, Levels)
        MAHO_SHADER_VALUE(float, Border)
        MAHO_SHADER_VALUE(float, Cone)
        MAHO_SHADER_VALUE(float, RayNear)
        MAHO_SHADER_VALUE(float, LengthScale)
    MAHO_END_SHADER_PARAMETERS()
    static inline const std::string Source = std::string(R"glsl(#version 460
#include <Maho/Parameters.glsl>
)glsl") + ClipmapSource + R"glsl(
vec4 readVector(uint i) {
    return uintBitsToFloat(uvec4(ProjectionData[i],ProjectionData[i+1u],ProjectionData[i+2u],ProjectionData[i+3u]));
}
// The live path has at most 17 * 16384 pages. The quantized depth
// bound is in [1,257], so a 19-bit page and a 9-bit bound fit in a
// single atomic word. Even a request for page zero is nonzero.
shared uint pageBounds[64];
void publishBound(uint word) {
    if(atomicMax(Feedback[word>>9u],word&511u)==0u)atomicAdd(Counters[8],1u);
}
void mark(uint level,ivec2 p,uint farthest) {
    uint i=level*16384u+uint(p.y)*128u+uint(p.x);
    uint slot=(uint(p.x)+7u*uint(p.y)+19u*level)&63u;
    uint word=(i<<9u)|farthest;
    uint old=atomicMax(pageBounds[slot],word);
    // For the same page, max(word) keeps the exact farthest bound.
    // For different pages, the larger packed key stays in the slot.
    // Forward the loser immediately, including an evicted aggregate.
    if(old!=0u && (old>>9u)!=i)publishBound(min(old,word));
}
void requestPages(){
    ivec2 xy=ivec2(gl_GlobalInvocationID.xy), extent=textureSize(Depth,0);
    if(any(greaterThanEqual(xy,extent)))return;
    float z=texelFetch(Depth,xy,0).x;
    if(!(z>0. && z<=1.))return;
    vec2 ndc=(vec2(xy)+.5)*(2./vec2(extent))-1.;
    vec4 h=Params.ClipToWorld*vec4(ndc,z,1.);
    // Match depth reconstruction in the lighting pass even for a
    // homogeneous rescaling of the inverse projection.
    if(!(h.w>0.))return;
    vec3 p=h.xyz*(1./h.w);
    if(any(isinf(p))||any(isnan(p)))return;
    vec4 pivot=readVector(40u);
    float distanceToEye=length(p-pivot.xyz);
    float lod=VsmClipmapLod(distanceToEye,pivot.w,readVector(36u));
    uint level=uint(clamp(lod,0.,float(Params.Levels-1u)));
    uint b=level*44u;
    mat4 m=mat4(readVector(b),readVector(b+4u),readVector(b+8u),readVector(b+12u));
    vec3 uvz=(m*vec4(p,1.)).xyz;
    if(!all(greaterThanEqual(uvz,vec3(0)))||!all(lessThanEqual(uvz,vec3(1))))return;
    vec2 page=uvz.xy*128.;
    // The filter may cross the boundary of an isolated receiver. Follow
    // its projected cone, capped at the same one-page radius as sampling.
    float reach=max(Params.RayNear,distanceToEye*Params.LengthScale)*Params.Cone;
    float radius=max(Params.Border,min(1.,reach*32./(pivot.w*exp2(float(level)))));
    ivec2 lo=clamp(ivec2(floor(page-radius)),ivec2(0),ivec2(127));
    ivec2 hi=clamp(ivec2(floor(page+radius)),ivec2(0),ivec2(127));
    // Quantize *outward* along light travel. Zero means unrequested.
    // One interval covers small Z motion without churning cached pages.
    uint farthest=1u+uint(ceil((1.-uvz.z)*256.));
    for(int y=lo.y;y<=hi.y;++y)for(int x=lo.x;x<=hi.x;++x)mark(level,ivec2(x,y),farthest);
}
void main() {
    uint lane=gl_LocalInvocationIndex;
    pageBounds[lane]=0u;
    barrier();
    // Invalid depth and clipped invocations still reach both barriers.
    requestPages();
    barrier();
    uint word=pageBounds[lane];
    if(word!=0u)publishBound(word);
}
)glsl";
};

// Evaluate pressure against the unbiased receiver set. For a static view
// with one dominant LOD, a controller driven by the previous coarsened
// count would see alternating overload and underuse indefinitely.
// Only generate alternative bitmaps under pressure or during recovery.
// Whole pages nest exactly because each origin snaps to its own page grid.
struct FCoarsen
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(ProjectionData)
        MAHO_READ_WRITE_BUFFER(Feedback)
        MAHO_READ_BUFFER(Counters)
        MAHO_READ_BUFFER(Cache)
        MAHO_SHADER_VALUE(std::uint32_t, Levels)
        MAHO_SHADER_VALUE(std::uint32_t, Slots)
        MAHO_SHADER_VALUE(std::uint32_t, Budget)
        MAHO_SHADER_VALUE(std::uint32_t, MaxShift)
        MAHO_SHADER_VALUE(std::uint32_t, CameraCut)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
vec2 origin(uint level) {
    uint b=level*44u;
    return 128.*uintBitsToFloat(uvec2(ProjectionData[b+12u],ProjectionData[b+13u]));
}
void main(){
    if(Counters[8]<=Params.Budget && (Params.CameraCut!=0u || Cache[2u*Params.Slots]==0u))return;
    uint i=gl_GlobalInvocationID.x;
    if(Feedback[i]==0u)return;
    uint level=i/16384u;
    vec2 p=vec2(i%128u,(i/128u)%128u)+.5-origin(level);
    uint pages=Params.Levels*16384u;
    for(uint shift=1u;shift<=Params.MaxShift;++shift) {
        uint target=min(level+shift,Params.Levels-1u);
        vec2 q=p*exp2(float(level)-float(target))+origin(target);
        uvec2 page=uvec2(clamp(q,vec2(0),vec2(127)));
        uint addr=shift*pages+target*16384u+page.y*128u+page.x;
        // Reproject the far bound into the parent's snapped Z interval.
        uint a=level*44u, b=target*44u;
        float ratio=uintBitsToFloat(ProjectionData[b+26u])/uintBitsToFloat(ProjectionData[a+26u]);
        float z=1.-float(Feedback[i]-1u)/256.;
        float remapped=(z-uintBitsToFloat(ProjectionData[a+14u]))*ratio+uintBitsToFloat(ProjectionData[b+14u]);
        uint farthest=1u+uint(ceil(clamp(1.-remapped+1.e-5,0.,1.)*256.));
        if(atomicMax(Feedback[addr],farthest)==0u)
            atomicAdd(Feedback[(Params.MaxShift+1u)*pages+shift-1u],1u);
    }
}
)glsl";
};

// Pick the finest set that fits, including on a cut. Recovery requires
// the finer set to fit for ten successive accepted graphs. Equality must
// qualify too, otherwise small grants can remain permanently coarsened.
// No readback, frame index, or assumption about the number of graphs in flight.
struct FPressure
{
    static constexpr FShaderGroupSize GroupSize{1,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_WRITE_BUFFER(Cache)
        MAHO_READ_WRITE_BUFFER(Counters)
        MAHO_READ_BUFFER(Feedback)
        MAHO_READ_WRITE_BUFFER(Table)
        MAHO_SHADER_VALUE(std::uint32_t, Slots)
        MAHO_SHADER_VALUE(std::uint32_t, Pages)
        MAHO_SHADER_VALUE(std::uint32_t, Budget)
        MAHO_SHADER_VALUE(std::uint32_t, MaxShift)
        MAHO_SHADER_VALUE(std::uint32_t, CameraCut)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
uint demand(uint shift){
    return shift==0u ? Counters[8] : Feedback[(Params.MaxShift+1u)*Params.Pages+shift-1u];
}
void main(){
    uint state=2u*Params.Slots;
    uint previous=Params.CameraCut!=0u ? 0u : min(Params.MaxShift,Cache[state]);
    uint target=0u;
    while(target<Params.MaxShift && demand(target)>Params.Budget)++target;
    uint shift=target, stable=0u;
    if(target<previous && demand(previous)<=Params.Slots){
        shift=previous;
        if(demand(previous-1u)<=Params.Budget){
            stable=Cache[state+1u]+1u;
            if(stable>=10u){ --shift; stable=0u; }
        }
    }
    Cache[state]=shift;
    Cache[state+1u]=stable;
    Table[21844u]=shift; // last mip of level zero is unused for clipmaps
    Counters[9]=shift;
    Counters[11]=previous;
    Counters[12]=target;
    Counters[15]=stable;
    Counters[18]=Params.Budget;
    uint selected=demand(shift);
    Counters[19]=selected-min(selected,Params.Budget);
}
)glsl";
};
} // namespace Maho::VirtualShadow::Detail
