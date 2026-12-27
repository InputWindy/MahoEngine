// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <VirtualShadowMap/VirtualShadowMap.h>

namespace Maho::VirtualShadow::Detail
{
// One lane per physical slot. Reproject last frame's virtual identity into
// this clipmap BEFORE allocating misses, including one-page XY scrolls.
struct FKeepPages
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Feedback)
        MAHO_READ_BUFFER(Scroll)
        MAHO_READ_BUFFER(Invalid)
        MAHO_READ_WRITE_BUFFER(Cache)
        MAHO_READ_WRITE_BUFFER(Table)
        MAHO_READ_WRITE_BUFFER(Counters)
        MAHO_WRITE_BUFFER(Jobs)
        MAHO_SHADER_VALUE(std::uint32_t, Side)
        MAHO_SHADER_VALUE(std::uint32_t, KeepLayout)
        MAHO_SHADER_VALUE(std::uint32_t, Reuse)
        MAHO_SHADER_VALUE(std::uint32_t, Edits)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
bool keep(uint slot) {
    if (Params.KeepLayout==0u) return false;
    uint old=Cache[slot];
    if (old==0u) return false;
    uint a=old-1u, level=a/21845u, page=a%21845u;
    if (Scroll[3u*level]==0u) return false;
    ivec2 xy=ivec2(page%128u,page/128u)+ivec2(Scroll[3u*level+1u],Scroll[3u*level+2u]);
    if(any(lessThan(xy,ivec2(0))) || any(greaterThanEqual(xy,ivec2(128)))) return false;
    uint address=level*21845u+uint(xy.y)*128u+uint(xy.x);
    if (Feedback[address*5u]==0u) return false;
    bool refresh=Params.Reuse==0u;
    for(uint j=0u;j<Params.Edits&&!refresh;++j){
        uint b=4u*(level*Params.Edits+j);
        if(uint(xy.x)>=Invalid[b] && uint(xy.y)>=Invalid[b+1u] &&
           uint(xy.x)<=Invalid[b+2u] && uint(xy.y)<=Invalid[b+3u]) refresh=true;
    }
    Cache[slot]=address+1u;
    // Repaint invalidated pages in the original slot. Repacking identical
    // geometry at another atlas origin changes subpixel rounding on edges.
    Table[address]=(refresh?0xc8000000u:0xcc000000u) | (slot%Params.Side) | ((slot/Params.Side)<<10u);
    if(!refresh)atomicAdd(Counters[2],1u);
    return true;
}
void main() {
    uint slot=gl_GlobalInvocationID.x;
    if(slot>=Params.Side*Params.Side)return;
    Jobs[17u*slot]=0u;
    if(keep(slot))return;
    Cache[slot]=0u;
}
)glsl";
};

// Match the k-th unassigned virtual address with the k-th free physical
// slot. Atomic append order depends on GPU scheduling and changes both the
// raster origin and the subset of pages visible when the pool is exhausted.
// Encode 64 requests and 64 slots per block, independent of subgroup size.
struct FPageMasks
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Feedback)
        MAHO_READ_BUFFER(Table)
        MAHO_READ_BUFFER(Cache)
        MAHO_WRITE_BUFFER(Masks)
        MAHO_SHADER_VALUE(std::uint32_t, Pages)
        MAHO_SHADER_VALUE(std::uint32_t, Slots)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
shared uint bits[4];
void main(){
    uint lane=gl_LocalInvocationIndex, i=gl_GlobalInvocationID.x;
    if(lane<4u)bits[lane]=0u;
    barrier();
    uint word=lane>>5u, bit=1u<<(lane&31u);
    if(i<Params.Pages){
        uint addr=(i/16384u)*21845u+(i%16384u);
        if(Feedback[addr*5u]!=0u && Table[addr]==0u)atomicOr(bits[word],bit);
    }
    if(i<Params.Slots && Cache[i]==0u)atomicOr(bits[word+2u],bit);
    barrier();
    if(lane<4u)Masks[gl_WorkGroupID.x*4u+lane]=bits[lane];
}
)glsl";
};

// One workgroup per list. Each lane scans a contiguous slice of the compact
// bitset. The last entry is a sentinel containing the total number of bits.
struct FPageRanks
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Masks)
        MAHO_WRITE_BUFFER(Ranks)
        MAHO_SHADER_VALUE(std::uint32_t, PageBlocks)
        MAHO_SHADER_VALUE(std::uint32_t, SlotBlocks)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
shared uint totals[64];
uint pop(uint block,uint list) {
    uint b=block*4u+list*2u;
    return uint(bitCount(Masks[b])+bitCount(Masks[b+1u]));
}
void main(){
    uint list=gl_WorkGroupID.x, lane=gl_LocalInvocationIndex;
    uint n=list==0u ? Params.PageBlocks : Params.SlotBlocks;
    uint begin=n*lane/64u, end=n*(lane+1u)/64u, total=0u;
    for(uint i=begin;i<end;++i)total+=pop(i,list);
    totals[lane]=total;
    barrier();
    uint rank=0u;
    for(uint i=0u;i<lane;++i)rank+=totals[i];
    for(uint i=begin;i<end;++i){
        Ranks[2u*i+list]=rank;
        rank+=pop(i,list);
    }
    if(lane==63u)Ranks[2u*n+list]=rank;
}
)glsl";
};

// Only mip zero is used by the directional clipmap. Physical addresses
// are private; the table is the sole input to the existing light sampler.
struct FAssignPages
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(ProjectionData)
        MAHO_READ_BUFFER(Masks)
        MAHO_READ_BUFFER(Ranks)
        MAHO_READ_WRITE_BUFFER(Cache)
        MAHO_READ_WRITE_BUFFER(Table)
        MAHO_READ_WRITE_BUFFER(Counters)
        MAHO_READ_WRITE_BUFFER(Jobs)
        MAHO_SHADER_VALUE(std::uint32_t, Side)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
uint allocateSlot(uint i) {
    uint block=i>>6u, word=(i>>5u)&1u;
    uint rank=Ranks[2u*block];
    if(word!=0u)rank+=uint(bitCount(Masks[4u*block]));
    rank+=uint(bitCount(Masks[4u*block+word]&((1u<<(i&31u))-1u)));
    uint lo=0u, hi=(Params.Side*Params.Side+63u)/64u;
    if(rank>=Ranks[2u*hi+1u])return 0xffffffffu;
    while(lo+1u<hi){
        uint mid=(lo+hi)>>1u;
        if(Ranks[2u*mid+1u]<=rank)lo=mid;else hi=mid;
    }
    rank-=Ranks[2u*lo+1u];
    uint bits=Masks[lo*4u+2u], first=uint(bitCount(bits)), slot=lo*64u;
    if(rank>=first){rank-=first;slot+=32u;bits=Masks[lo*4u+3u];}
    for(uint j=0u;j<rank;++j)bits&=bits-1u;
    return slot+uint(findLSB(bits));
}
void main(){
    uint i=gl_GlobalInvocationID.x, level=i/16384u, page=i%16384u;
    uint addr=level*21845u+page;
    // Retain only keeps pages requested by this view. Masks contains
    // the remaining requests, so allocation need not rescan the depth marks.
    uint prior=Table[addr];
    if(prior==0u && (Masks[4u*(i>>6u)+((i>>5u)&1u)]&(1u<<(i&31u)))==0u)return;
    atomicAdd(Counters[1],1u);
    if((prior&0x04000000u)!=0u)return;
    uint slot=(prior&1023u)+((prior>>10u)&1023u)*Params.Side;
    if(prior==0u){
        slot=allocateSlot(i);
        if(slot==0xffffffffu){atomicAdd(Counters[4],1u);return;}
    }
    uint j=slot*17u;
    uint px=page%128u,py=page/128u;
    Cache[slot]=addr+1u;
    Table[addr]=0xc8000000u | (slot%Params.Side) | ((slot/Params.Side)<<10u);
    Jobs[j]=addr+1u;
    for(uint c=0u;c<16u;c+=4u){
        uint b=level*44u+c;
        float w=uintBitsToFloat(ProjectionData[b+3u]);
        Jobs[j+1u+c]=floatBitsToUint(256.0*uintBitsToFloat(ProjectionData[b])-float(2u*px+1u)*w);
        Jobs[j+2u+c]=floatBitsToUint(256.0*uintBitsToFloat(ProjectionData[b+1u])-float(2u*py+1u)*w);
        Jobs[j+3u+c]=ProjectionData[b+2u];
        Jobs[j+4u+c]=ProjectionData[b+3u];
    }
    atomicAdd(Counters[3],1u);
    atomicOr(Counters[10],1u<<level);
}
)glsl";
};

// Project the cluster once per populated dirty level. Do not dispatch
// one copy of the scene per page. No readback or per-page host loop.
struct FBinCasters
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(ProjectionData)
        MAHO_READ_BUFFER(Clusters)
        MAHO_READ_BUFFER(Table)
        MAHO_WRITE_BUFFER(Commands)
        MAHO_WRITE_BUFFER(Draws)
        MAHO_READ_WRITE_BUFFER(Counters)
        MAHO_READ_WRITE_BUFFER(Rejected)
        MAHO_SHADER_VALUE(std::uint32_t, Side)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_SHADER_VALUE(std::uint32_t, Levels)
        MAHO_SHADER_VALUE(std::uint32_t, ClusterCount)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
vec4 columnAt(uint i){
    return uintBitsToFloat(uvec4(ProjectionData[i],ProjectionData[i+1u],ProjectionData[i+2u],ProjectionData[i+3u]));
}
void emitDraw(uint slot,uint c){
    uint i=atomicAdd(Counters[6],1u);
    if(i>=Params.Capacity){atomicOr(Rejected[slot],1u);return;}
    uint n=Clusters[c+7u];
    Commands[5u*i]=n;Commands[5u*i+1u]=1u;Commands[5u*i+2u]=Clusters[c+3u];
    Commands[5u*i+3u]=0u;Commands[5u*i+4u]=i;
    Draws[2u*i]=slot;Draws[2u*i+1u]=Clusters[c+8u];
    atomicAdd(Counters[0],1u);
    atomicAdd(Counters[7],n/3u);
}
void main(){
    if(Counters[3]==0u)return;
    for(uint i=gl_GlobalInvocationID.x;i<Params.ClusterCount;i+=gl_NumWorkGroups.x*64u) {
        uint c=i*12u;
        vec3 lo=uintBitsToFloat(uvec3(Clusters[c],Clusters[c+1u],Clusters[c+2u]));
        vec3 hi=uintBitsToFloat(uvec3(Clusters[c+4u],Clusters[c+5u],Clusters[c+6u]));
        vec3 center=lo*.5+hi*.5, ext=hi*.5-lo*.5;
        for(uint level=0u;level<Params.Levels;++level) {
            if((Counters[10]&(1u<<level))==0u)continue;
            uint p=level*44u;
            mat4 m=mat4(columnAt(p),columnAt(p+4u),columnAt(p+8u),columnAt(p+12u));
            vec3 uvz=(m*vec4(center,1)).xyz;
            mat3 mag=mat3(abs(m[0].xyz),abs(m[1].xyz),abs(m[2].xyz));
            vec3 span=mag*ext+2.e-6*(vec3(1)+abs(m[3].xyz)+mag*(abs(center)+ext));
            if(any(lessThan(uvz+span,vec3(0)))||any(greaterThan(uvz-span,vec3(1))))continue;
            uvec2 a=uvec2(clamp((uvz.xy-span.xy)*128.,vec2(0),vec2(127)));
            uvec2 b=uvec2(clamp((uvz.xy+span.xy)*128.,vec2(0),vec2(127)));
            for(uint y=a.y;y<=b.y;++y)for(uint x=a.x;x<=b.x;++x) {
                uint entry=Table[level*21845u+y*128u+x];
                if((entry&0xc4000000u)!=0xc0000000u)continue;
                uint slot=(entry&1023u)+((entry>>10u)&1023u)*Params.Side;
                emitDraw(slot,c);
            }
        }
    }
}
)glsl";
};

// A partial occluder set must never participate in lighting or in the
// next frame's cache. It is safe to leave unreferenced pixels in the pool.
struct FRevokePages
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Rejected)
        MAHO_READ_WRITE_BUFFER(Cache)
        MAHO_READ_WRITE_BUFFER(Table)
        MAHO_READ_WRITE_BUFFER(Counters)
        MAHO_READ_WRITE_BUFFER(Jobs)
        MAHO_SHADER_VALUE(std::uint32_t, Slots)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main(){
    uint slot=gl_GlobalInvocationID.x;
    if(slot>=Params.Slots||Rejected[slot]==0u)return;
    Jobs[17u*slot]=0u;
    Table[Cache[slot]-1u]=0u;
    Cache[slot]=0u;
    atomicAdd(Counters[5],1u);
}
)glsl";
};
} // namespace Maho::VirtualShadow::Detail
