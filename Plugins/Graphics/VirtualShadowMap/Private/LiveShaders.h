// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <VirtualShadowMap/VirtualShadowMap.h>
#include <string>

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
        MAHO_SHADER_VALUE(std::uint32_t, Retain)
        MAHO_SHADER_VALUE(std::uint32_t, Pages)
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
    uint slots=Params.Side*Params.Side;
    uint offset=Counters[9]*Params.Pages;
    uint farthest=Feedback[offset+level*16384u+uint(xy.y)*128u+uint(xy.x)];
    bool used=farthest!=0u;
    bool refresh=Params.Reuse==0u || farthest>Cache[slots*2u+2u+slot];
    for(uint j=0u;j<Params.Edits&&!refresh;++j){
        uint b=4u*(level*Params.Edits+j);
        if(uint(xy.x)>=Invalid[b] && uint(xy.y)>=Invalid[b+1u] &&
           uint(xy.x)<=Invalid[b+2u] && uint(xy.y)<=Invalid[b+3u]) refresh=true;
    }
    if(!used){
        // Never cache an invalidated page, even if it was outside the
        // receiver set at the moment the geometry changed.
        uint age=Cache[slots+slot];
        if(refresh||age>=Params.Retain)return false;
        Cache[slot]=address+1u;
        Cache[slots+slot]=age+1u;
        atomicAdd(Counters[13],1u);
        return true;
    }
    Cache[slots+slot]=0u;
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
        MAHO_READ_BUFFER(Counters)
        MAHO_WRITE_BUFFER(Masks)
        MAHO_SHADER_VALUE(std::uint32_t, Pages)
        MAHO_SHADER_VALUE(std::uint32_t, Slots)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
// Six 64-bit masks per block: requests, free slots, then idle slots
// by age (>4, 3-4, 2, 1). Empty slots and older entries go first.
shared uint bits[12];
void main(){
    uint lane=gl_LocalInvocationIndex, i=gl_GlobalInvocationID.x;
    if(lane<12u)bits[lane]=0u;
    barrier();
    uint word=lane>>5u, bit=1u<<(lane&31u);
    if(i<Params.Pages){
        uint addr=(i/16384u)*21845u+(i%16384u);
        if(Feedback[i+(Counters[9]*Params.Pages)]!=0u && Table[addr]==0u)atomicOr(bits[word],bit);
    }
    if(i<Params.Slots){
        if(Cache[i]==0u)atomicOr(bits[word+2u],bit);
        else {
            uint age=Cache[Params.Slots+i];
            if(age!=0u){
                uint offset=age>4u ? 4u : age>2u ? 6u : age==2u ? 8u : 10u;
                atomicOr(bits[word+offset],bit);
            }
        }
    }
    barrier();
    if(lane<12u)Masks[gl_WorkGroupID.x*12u+lane]=bits[lane];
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
    uint b=block*12u+list*2u;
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
        Ranks[6u*i+list]=rank;
        rank+=pop(i,list);
    }
    if(lane==63u)Ranks[6u*n+list]=rank;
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
        MAHO_READ_WRITE_BUFFER(Dirty)
        MAHO_SHADER_VALUE(std::uint32_t, Side)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
uint allocateSlot(uint i) {
    uint block=i>>6u, word=(i>>5u)&1u;
    uint rank=Ranks[6u*block];
    if(word!=0u)rank+=uint(bitCount(Masks[12u*block]));
    rank+=uint(bitCount(Masks[12u*block+word]&((1u<<(i&31u))-1u)));
    uint lo=0u, hi=(Params.Side*Params.Side+63u)/64u;
    uint list=1u;
    while(list<6u){
        uint count=Ranks[6u*hi+list];
        if(rank<count)break;
        rank-=count;
        ++list;
    }
    if(list==6u)return 0xffffffffu;
    if(list>1u)atomicAdd(Counters[14],1u);
    while(lo+1u<hi){
        uint mid=(lo+hi)>>1u;
        if(Ranks[6u*mid+list]<=rank)lo=mid;else hi=mid;
    }
    rank-=Ranks[6u*lo+list];
    uint start=lo*12u+list*2u;
    uint bits=Masks[start], first=uint(bitCount(bits)), slot=lo*64u;
    if(rank>=first){rank-=first;slot+=32u;bits=Masks[start+1u];}
    for(uint j=0u;j<rank;++j)bits&=bits-1u;
    return slot+uint(findLSB(bits));
}
void main(){
    uint i=gl_GlobalInvocationID.x, level=i/16384u, page=i%16384u;
    uint addr=level*21845u+page;
    // Retain only publishes pages requested by this view. Masks contains
    // the remaining requests, so allocation need not rescan the depth marks.
    uint prior=Table[addr];
    if(prior==0u && (Masks[12u*(i>>6u)+((i>>5u)&1u)]&(1u<<(i&31u)))==0u)return;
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
    Cache[Params.Side*Params.Side+slot]=0u;
    Cache[Params.Side*Params.Side*2u+2u+slot]=257u; // empty geometry covers all receivers
    Table[addr]=0xc8000000u | (slot%Params.Side) | ((slot/Params.Side)<<10u);
    atomicOr(Dirty[Params.Side*Params.Side+(i>>5u)],1u<<(i&31u));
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

// One dispatch tests spatial groups and visits only intersecting members.
// Both layouts use the same fine page test. Grouped input needs neither a
// list allocation nor an extra indirect dispatch per view.
template<bool Grouped>
struct TBinCasters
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
        MAHO_READ_BUFFER(Feedback)
        MAHO_SHADER_VALUE(std::uint32_t, Side)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_SHADER_VALUE(std::uint32_t, ClusterCount)
        MAHO_SHADER_VALUE(std::uint32_t, Pages)
        MAHO_SHADER_VALUE(float, BaseError)
    MAHO_END_SHADER_PARAMETERS()
    static inline const auto Source = std::string("#version 460\n") + (Grouped ? "#define SPATIAL_GROUPS\n" : "") + R"glsl(
#include <Maho/Parameters.glsl>
vec4 columnAt(uint i){
    return uintBitsToFloat(uvec4(ProjectionData[i],ProjectionData[i+1u],ProjectionData[i+2u],ProjectionData[i+3u]));
}
#ifdef SPATIAL_GROUPS
bool touchesDirty(uint level,vec3 center,vec3 ext){
    uint p=level*44u;
    mat4 m=mat4(columnAt(p),columnAt(p+4u),columnAt(p+8u),columnAt(p+12u));
    vec3 uvz=(m*vec4(center,1)).xyz;
    mat3 mag=mat3(abs(m[0].xyz),abs(m[1].xyz),abs(m[2].xyz));
    // Broader than the fine test, including the rounding of union bounds.
    vec3 span=mag*ext+1.e-5*(vec3(1)+abs(m[3].xyz)+mag*(abs(center)+ext));
    if(any(isnan(uvz))||any(isinf(uvz))||any(isnan(span))||any(isinf(span)))return true;
    if(any(lessThan(uvz+span,vec3(0)))||any(greaterThan(uvz-span,vec3(1))))return false;
    uvec2 a=uvec2(clamp((uvz.xy-span.xy)*128.,vec2(0),vec2(127)));
    uvec2 b=uvec2(clamp((uvz.xy+span.xy)*128.,vec2(0),vec2(127)));
    uint base=Params.Side*Params.Side+level*512u;
    for(uint y=a.y;y<=b.y;++y)for(uint w=a.x>>5u;w<=(b.x>>5u);++w){
        uint bits=Rejected[base+y*4u+w];
        if(w==(a.x>>5u))bits&=0xffffffffu<<(a.x&31u);
        if(w==(b.x>>5u))bits&=0xffffffffu>>(31u-(b.x&31u));
        if(bits!=0u)return true;
    }
    return false;
}

uint coarseLevels(uint g){
    uint c=(Params.ClusterCount+g)*12u;
    vec3 lo=uintBitsToFloat(uvec3(Clusters[c],Clusters[c+1u],Clusters[c+2u]));
    vec3 hi=uintBitsToFloat(uvec3(Clusters[c+4u],Clusters[c+5u],Clusters[c+6u]));
    vec3 center=lo*.5+hi*.5, ext=hi*.5-lo*.5;
    vec2 error=uintBitsToFloat(uvec2(Clusters[c+9u],Clusters[c+10u]));
    uint levels=Counters[10], hits=0u;
    while(levels!=0u){
        uint level=uint(findLSB(levels));
        levels&=levels-1u;
        float budget=Params.BaseError*float(1u<<level);
        if(budget<error.x || (error.y>0. && budget>=error.y))continue;
        if(touchesDirty(level,center,ext)) hits|=1u<<level;
    }
    return hits;
}
#endif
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
void testCluster(uint i,uint activeLevels){
    uint c=i*12u;
    vec3 lo=uintBitsToFloat(uvec3(Clusters[c],Clusters[c+1u],Clusters[c+2u]));
    vec3 hi=uintBitsToFloat(uvec3(Clusters[c+4u],Clusters[c+5u],Clusters[c+6u]));
    vec3 center=lo*.5+hi*.5, ext=hi*.5-lo*.5;
    // Identical thresholds for every page in one orthographic level.
    // Select whole replacement groups, including across tile borders.
    vec2 error=uintBitsToFloat(uvec2(Clusters[c+9u],Clusters[c+10u]));
    while(activeLevels!=0u){
        uint level=uint(findLSB(activeLevels));
        activeLevels&=activeLevels-1u;
        float budget=Params.BaseError*float(1u<<level);
        if(budget<error.x || (error.y>0. && budget>=error.y))continue;
        uint p=level*44u;
        mat4 m=mat4(columnAt(p),columnAt(p+4u),columnAt(p+8u),columnAt(p+12u));
        vec3 uvz=(m*vec4(center,1)).xyz;
        mat3 mag=mat3(abs(m[0].xyz),abs(m[1].xyz),abs(m[2].xyz));
        vec3 eps=2.e-6*(vec3(1)+abs(m[3].xyz)+mag*(abs(center)+ext));
        vec3 span=mag*ext+eps;
        if(any(lessThan(uvz+span,vec3(0)))||any(greaterThan(uvz-span,vec3(1))))continue;
        uvec2 a=uvec2(clamp((uvz.xy-span.xy)*128.,vec2(0),vec2(127)));
        uvec2 b=uvec2(clamp((uvz.xy+span.xy)*128.,vec2(0),vec2(127)));
        // Also test the normals of all three projected box edges.
        // Together with the XY bounds these are the separating axes
        // of the projected 3D box and the square page.
        vec3 u=vec3(m[0].x,m[1].x,m[2].x);
        vec3 v=vec3(m[0].y,m[1].y,m[2].y);
        vec3 d=abs(u.yzx*v.zxy-u.zxy*v.yzx);
        vec3 radius=d.yzx*ext.zxy+d.zxy*ext.yzx
            +(eps.x+1./256.)*abs(v)+(eps.y+1./256.)*abs(u);
        uint base=Counters[9]*Params.Pages+level*16384u;
        // Intersect a row with the dirty-page mask before loading the
        // table. Wide bounds otherwise visit thousands of empty pages.
        for(uint y=a.y;y<=b.y;++y)for(uint w=a.x>>5u;w<=(b.x>>5u);++w) {
            uint bits=Rejected[Params.Side*Params.Side+level*512u+y*4u+w];
            if(w==(a.x>>5u))bits&=0xffffffffu<<(a.x&31u);
            if(w==(b.x>>5u))bits&=0xffffffffu>>(31u-(b.x&31u));
            while(bits!=0u){
                uint x=w*32u+uint(findLSB(bits));
                bits&=bits-1u;
                float farthest=1.-float(Feedback[base+y*128u+x]-1u)/256.;
                if(uvz.z+span.z<farthest)continue;
                vec2 delta=(vec2(x,y)+.5)/128.-uvz.xy;
                if(any(greaterThan(abs(delta.x*v-delta.y*u),radius)))continue;
                uint entry=Table[level*21845u+y*128u+x];
                uint slot=(entry&1023u)+((entry>>10u)&1023u)*Params.Side;
                emitDraw(slot,c);
            }
        }
    }
}
void main(){
    if(Counters[3]==0u)return;
#ifdef SPATIAL_GROUPS
    // Two sets of 32 invocations share a workgroup but never share data.
    // No assumptions about native subgroup width or ballot support.
    uint groups=(Params.ClusterCount+63u)/64u;
    uint lane=gl_GlobalInvocationID.x%32u;
    for(uint g=gl_GlobalInvocationID.x/32u;g<groups;g+=gl_NumWorkGroups.x*2u){
        uint levels=coarseLevels(g);
        if(levels==0u)continue;
        uint count=min(64u,Params.ClusterCount-g*64u);
        if(lane==0u){
            atomicAdd(Counters[16],1u);
            atomicAdd(Counters[17],count);
        }
        for(uint j=lane;j<count;j+=32u)testCluster(g*64u+j,levels);
    }
#else
    uint stride=gl_NumWorkGroups.x*64u;
    if(gl_GlobalInvocationID.x==0u)Counters[17]=Params.ClusterCount;
    for(uint i=gl_GlobalInvocationID.x;i<Params.ClusterCount;i+=stride)testCluster(i,Counters[10]);
#endif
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
        MAHO_READ_BUFFER(Feedback)
        MAHO_READ_WRITE_BUFFER(Cache)
        MAHO_READ_WRITE_BUFFER(Table)
        MAHO_READ_WRITE_BUFFER(Counters)
        MAHO_READ_WRITE_BUFFER(Jobs)
        MAHO_SHADER_VALUE(std::uint32_t, Slots)
        MAHO_SHADER_VALUE(std::uint32_t, Pages)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main(){
    uint slot=gl_GlobalInvocationID.x;
    if(slot>=Params.Slots||Jobs[17u*slot]==0u)return;
    if(Rejected[slot]==0u){
        uint a=Cache[slot]-1u;
        uint i=Counters[9]*Params.Pages+(a/21845u)*16384u+a%21845u;
        Cache[Params.Slots*2u+2u+slot]=Feedback[i];
        return;
    }
    Jobs[17u*slot]=0u;
    Table[Cache[slot]-1u]=0u;
    Cache[slot]=0u;
    atomicAdd(Counters[5],1u);
}
)glsl";
};
} // namespace Maho::VirtualShadow::Detail
