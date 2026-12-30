// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

namespace Maho::VirtualShadow
{
inline constexpr char SamplingShaders[] = R"glsl(
vec4 vsmRow(uint i) { return uintBitsToFloat(VsmData[i]); }
uint vsmBase(uint projection) { return 5u + 6u*projection; }
mat4 vsmTransform(uint base) {
    return mat4(vsmRow(base),vsmRow(base+1u),vsmRow(base+2u),vsmRow(base+3u));
}

// A mapping is valid only at its own mip. Never offset into an adjacent
// physical tile or treat a redirect as an address at the original scale.
ivec2 vsmTile(uint projection, uint mip, ivec2 page) {
    uint dim=128u>>mip;
    uint mipStart=(16384u-dim*dim)*4u/3u;
    uint address=projection*21845u+mipStart+uint(page.y)*dim+uint(page.x);
    if(address>=uint(VsmPageTable.length()))return ivec2(-1);
    uint entry=VsmPageTable[address];
    if ((entry&0x83f00000u)!=0x80000000u) return ivec2(-1);
    ivec2 tile=ivec2(entry&1023u,(entry>>10u)&1023u)*128;
    if (any(greaterThanEqual(tile,textureSize(VsmPhysicalDepth,0)))) return ivec2(-1);
    return tile;
}
float vsmDepth(ivec2 tile, ivec2 texel) {
    return uintBitsToFloat(texelFetch(VsmPhysicalDepth,tile+(texel&127),0).r);
}
float vsmRotation(vec2 pixel) {
    return fract(52.982*fract(dot(pixel,vec2(.06711056,.00583715))));
}
vec2 vsmDisc(uint i, uint rays, float rotation, out float radial) {
    float angle=6.28318530718*rotation+float(i)*2.39996323;
    radial=sqrt((float(i)+.5)/float(rays));
    return vec2(cos(angle),sin(angle))*radial;
}
vec2 vsmInterval(uint i, uint steps, float phase) {
    // Stratify in sqrt(distance), then square both the sample location
    // and the lower boundary of its cell. Always testing the far boundary
    // instead would systematically shrink penumbras at low step counts.
    float x=float(steps-1u-i)+phase;
    vec2 t=vec2(x,i+1u==steps ? .5*x : x-.5)/float(steps);
    return t*t;
}

struct VsmPlane {
    vec3 center; // receiver UV and reverse depth at this level
    vec4 units;  // UV and depth per world unit, world units per texel
};
VsmPlane vsmPlane(uint level, vec3 world) {
    uint base=vsmBase(level);
    return VsmPlane((vsmTransform(base)*vec4(world,1)).xyz,vsmRow(base+4u));
}
struct VsmReceiver {
    vec3 world;
    uint first;
    uint end;
    VsmPlane plane;
    vec2 gradient;
    float slopeBias;
    vec2 localTexel;
    ivec2 tile;
};
float vsmHeight(VsmReceiver r, VsmPlane p, float depth, vec2 deltaTexels) {
    // Texel centres on a sloping receiver are not at the receiver's depth.
    // Compute the signed separation in light space, including the actual
    // nearest-texel offset, so a parallel occluder retains its separation.
    vec2 delta=deltaTexels/(p.units.xy*16384.);
    float h=(depth-p.center.z-vsmRow(1u).w)/p.units.z;
    if (!(depth>0.)) return -3.402823e38;
    return h-dot(r.gradient,delta)-r.slopeBias*p.units.w;
}
bool vsmFind(VsmReceiver r, vec2 offset, out float height, out ivec2 tile) {
    // Always begin at the requested level. A ray may start on a coarse
    // mapping and step back onto a finer neighbour across a page seam.
    for (uint level=r.first; level<r.end; ++level) {
        VsmPlane p=r.plane;
        if (level!=r.first) p=vsmPlane(level,r.world);
        vec3 q=p.center+vec3(offset*p.units.xy,0);
        if (!all(greaterThanEqual(q,vec3(0))) || !all(lessThanEqual(q,vec3(1)))) continue;
        ivec2 texel=min(ivec2(q.xy*16384.),ivec2(16383));
        tile=vsmTile(level,0u,texel>>7);
        if (tile.x<0) continue;
        height=vsmHeight(r,p,vsmDepth(tile,texel),vec2(texel)+.5-p.center.xy*16384.);
        if (level!=r.first) tile=ivec2(-1);
        return true;
    }
    return false;
}

void vsmSetSlope(inout VsmReceiver r, vec2 gradient, float slopeLimit) {
    float slope=length(gradient);
    r.gradient=gradient*min(1.,slopeLimit/max(slope,1.e-4));
    // Bound only the part not corrected by the plane equation. Charging
    // the same slope twice makes nearby shadows visibly detach.
    r.slopeBias=.25+.708*clamp(slope-slopeLimit,0.,slopeLimit);
}
// A smoothed or normal-mapped blade need not have the slope of its
// rasterized triangle. Trust the local depth plane only when all four
// samples agree and that plane passes through the receiver.
bool vsmFitReceiver(inout VsmReceiver r, ivec2 cell) {
    VsmPlane p=r.plane;
    vec2 f=r.localTexel-vec2(cell)-.5;
    float a=vsmDepth(r.tile,cell);
    float b=vsmDepth(r.tile,cell+ivec2(1,0));
    float c=vsmDepth(r.tile,cell+ivec2(0,1));
    float d=vsmDepth(r.tile,cell+ivec2(1,1));
    if (min(min(a,b),min(c,d))<=0.) return false;
    vec2 slope=vec2(b-a,c-a);
    // Float rounding in the plane-fit test is not a world-space bias.
    // Under a long depth range it could otherwise hide a separate caster.
    float touch=p.units.z*p.units.w*.25+vsmRow(1u).w;
    if (abs((d-c)-slope.x)>max(4.e-7,touch) ||
        abs((a-p.center.z)+dot(f,slope))>touch) return false;
    vsmSetSlope(r,slope*(p.units.xy*16384./p.units.z),vsmRow(2u).x);
    return true;
}
// radial is the ray radius on the unit source disc. Compare distances in
// world units divided by the source tangent, shared across all directions.
// support.x is the smallest disc containing both a skipped lower layer's
// cone and its observed interval. support.y is the first sampled opening.

// Keep the three relevant addresses in their native 10+10 layout.
// BindSampling checks the backing projection count. Invalid samples
// read only tile zero and transfer the entire ray to the scalar path.
int vsmRayMap(uint address, uvec2 limits) {
    uint entry=VsmPageTable[address];
    uvec2 tile=uvec2(entry,entry>>10u)&1023u;
    bool valid=(entry&0x83f00000u)==0x80000000u && all(lessThan(tile,limits));
    return valid ? int(entry&0xfffffu) : int(0x80000000u);
}
struct VsmRayPages {
    ivec2 origin;
    ivec4 packedTiles;
};
VsmRayPages vsmNeighbours(VsmReceiver r, ivec2 base, vec2 drift) {
    int address=int(r.first)*21845+base.y*128+base.x;
    int x=drift.x<0.?-1:1, y=drift.y<0.?-128:128;
    uvec2 limits=uvec2(textureSize(VsmPhysicalDepth,0))>>7u;
    int home=(r.tile.x>>7)|(r.tile.y<<3);
    return VsmRayPages(base*128, ivec4(home,vsmRayMap(uint(address+x),limits),
        vsmRayMap(uint(address+y),limits),vsmRayMap(uint(address+x+y),limits)));
}
// Only the address correction depends on a page transition. Keep
// the four depth fetches and the receiver calculation outside this
// branch, so a mixed wave does not execute its texture operations twice.
float vsmPacketDepth(int page, int x, int y) {
    ivec2 tile=(ivec2(page,page>>10)&1023)<<7;
    return vsmDepth(tile,ivec2(x,y));
}
vec4 vsmDepthPacket(VsmReceiver r, VsmRayPages pages, vec2 drift, vec2 delta, vec4 t, inout int status) {
    ivec4 x=ivec4(floor(r.localTexel.x+delta.x*t));
    ivec4 y=ivec4(floor(r.localTexel.y+delta.y*t));
    ivec4 p=pages.packedTiles;
    ivec4 ids=ivec4(p.x);
    // The remaining points of the packet are nearer the receiver.
    // Preserve local floor for home taps and recompute global UVs
    // only at transitions. Near a seam the latter may round back
    // onto the receiver's page, so select the tile after rounding.
    if (uint(x.x|y.x)>=128u) {
        bvec4 home=lessThan(uvec4(x|y),uvec4(128));
        ivec4 gx=ivec4((r.plane.center.x+(drift.x*t)*r.plane.units.x)*16384.)-pages.origin.x;
        ivec4 gy=ivec4((r.plane.center.y+(drift.y*t)*r.plane.units.y)*16384.)-pages.origin.y;
        x=mix(gx,x,home);
        y=mix(gy,y,home);
        bvec4 sameX=lessThan(uvec4(x),uvec4(128));
        bvec4 sameY=lessThan(uvec4(y),uvec4(128));
        ivec4 row0=mix(ivec4(p.y),ivec4(p.x),sameX);
        ivec4 row1=mix(ivec4(p.w),ivec4(p.z),sameX);
        ids=mix(row1,row0,sameY);
        status|=ids.x|ids.y|ids.z|ids.w;
    }
    vec4 depth=vec4(vsmPacketDepth(ids.x,x.x,y.x),vsmPacketDepth(ids.y,x.y,y.y),
                    vsmPacketDepth(ids.z,x.z,y.z),vsmPacketDepth(ids.w,x.w,y.w));
    vec4 dx=(vec4(x)+.5-r.localTexel.x)/(r.plane.units.x*16384.);
    vec4 dy=(vec4(y)+.5-r.localTexel.y)/(r.plane.units.y*16384.);
    vec4 slope=vec4(dot(r.gradient,vec2(dx.x,dy.x)),dot(r.gradient,vec2(dx.y,dy.y)),
                    dot(r.gradient,vec2(dx.z,dy.z)),dot(r.gradient,vec2(dx.w,dy.w)));
    vec4 h=(depth-r.plane.center.z-vsmRow(1u).w)/r.plane.units.z;
    h=h-slope-r.slopeBias*r.plane.units.w;
    return mix(vec4(-3.402823e38),h,greaterThan(depth,vec4(0)));
}
bool vsmSunHitPacket(VsmReceiver r, vec2 drift, float radial, float distanceLimit, uint steps,
                     float phase, float centerHeight, inout vec2 support, inout int status) {
    // A blocker belongs to the nearest sample's interval. A nearer layer
    // first seen behind the ray is not itself evidence of a hit.
    float upper=3.402823e38;
    bool covered=centerHeight>0.;
    float layer=3.402823e38;
    vec2 delta=drift*r.plane.units.xy*16384.;
    // March the interval boundaries relative to that same plane.
    float rise=max(0.,1.-dot(r.gradient,drift));
    ivec2 base=ivec2(r.plane.center.xy*128.);
    VsmRayPages pages=vsmNeighbours(r,base,drift);
    for (uint i=0u;i<steps;i+=4u) {
        // Only the fourth stratum can be the last. Integrate
        // the same four sample and boundary distances together.
        vec4 x=vec4(uvec4(steps-i)-uvec4(1u,2u,3u,4u))+phase;
        vec4 y=x-.5;
        if (i+4u==steps) y.w=.5*x.w;
        x/=float(steps);
        y/=float(steps);
        vec4 t=distanceLimit*(x*x);
        vec4 boundaries=distanceLimit*(y*y);
        vec4 values=vsmDepthPacket(r,pages,drift,delta,t,status);
        float ha=values.x,hb=values.y,hc=values.z,hd=values.w;
        // The upper edge of each complete interval is independent
        // of the other three depths. Resolve all four intersections
        // before touching the layer state, retaining the first hit.
        vec4 lo=boundaries*rise;
        bool hitA=ha>lo.x && ha<=upper;
        bool hitB=hb>lo.y && hb<=lo.x;
        bool hitC=hc>lo.z && hc<=lo.y;
        bool hitD=hd>lo.w && hd<=lo.z;
        bool hitAB=hitA||hitB;
        bool hitABC=hitAB||hitC;
        bool hit=hitABC||hitD;
        bool gap=min(min(ha,hb),min(hc,hd))<=0.;
        // With a nonpositive centre no ray can write support.x.
        // Before a positive centre sees its first gap, either it
        // stays covered (hit) or that gap discards the whole layer.
        // A missing sample in the fallback forces support.y=0.
        if (centerHeight>0. && (gap || !covered)) {
            // Distances decrease, so the last gap strictly before
            // the first hit is the minimum for this group.
            float opening=hd<=0. && !hitABC ? t.w :
                          hc<=0. && !hitAB  ? t.z :
                          hb<=0. && !hitA   ? t.y : t.x;
            bool opened=ha<=0. || (!hitA && hb<=0.) ||
                        (!hitAB && hc<=0.) || (!hitABC && hd<=0.);
            support.y=opened ? min(support.y,opening*radial) : support.y;
            covered=covered && !gap;
            vec4 h=vec4(ha,hb,hc,hd);
            vec4 layerAt=mix(vec4(3.402823e38),max(h,lo*radial),lessThanEqual(h,lo));
            // Fold from the far side. Only the suffix following
            // the last actual gap can reach the next interval.
            float v=ha<=0. ? 3.402823e38 : min(layer,layerAt.x);
            v=hb<=0. ? 3.402823e38 : min(v,layerAt.y);
            v=hc<=0. ? 3.402823e38 : min(v,layerAt.z);
            layer=hd<=0. ? 3.402823e38 : min(v,layerAt.w);
        }
        if (hit) return true;
        upper=lo.w;
    }
    if (covered || (centerHeight>0. && centerHeight<=upper)) return true;
    if (centerHeight>upper && layer<3.402823e38 && rise>0.)
        support.x=min(support.x,layer/rise);
    return false;
}
)glsl" R"glsl(

// The ordinary lookup only executes if the projected cone was
// outside the fast envelope, or a requested page was not resident.
bool vsmSunHit(VsmReceiver r, vec2 drift, float radial, float distanceLimit, uint steps,
               float phase, float centerHeight, inout vec2 support) {
    // A blocker belongs to the nearest sample's interval. A nearer layer
    // first seen behind the ray is not itself evidence of a hit.
    float upper=3.402823e38;
    bool covered=centerHeight>0.;
    float layer=3.402823e38;
    vec2 delta=drift*r.plane.units.xy*16384.;
    // March the interval boundaries relative to that same plane.
    float rise=max(0.,1.-dot(r.gradient,drift));
    for (uint i=0u; i<steps; ++i) {
        vec2 t=distanceLimit*vsmInterval(i,steps,phase);
        vec2 coord=r.localTexel+delta*t.x;
        float h;
        ivec2 tile;
        if (r.tile.x>=0 && all(greaterThanEqual(coord,vec2(0))) && all(lessThan(coord,vec2(128))))
            h=vsmHeight(r,r.plane,vsmDepth(r.tile,ivec2(coord)),floor(coord)+.5-r.localTexel);
        else if (!vsmFind(r,drift*t.x,h,tile)) {
            covered=false;
            support.y=0.; // Never infer overlap across missing data.
            continue; // An unavailable sample cannot split the interval.
        }
        float lower=t.y*rise;
        if (h>lower && h<=upper) return true;
        // The support ends at a gap. Keep the nearer layer only if it
        // remains connected to the centre after crossing this interval.
        bool gap=h<=0.;
        covered=covered && !gap;
        support.y=gap ? min(support.y,t.x*radial) : support.y;
        float nearer=min(layer,max(h,lower*radial));
        layer=gap ? 3.402823e38 : (h<=lower ? nearer : layer);
        upper=lower;
    }
    if (covered || (centerHeight>0. && centerHeight<=upper)) return true;
    if (centerHeight>upper && layer<3.402823e38 && rise>0.)
        support.x=min(support.x,layer/rise);
    return false;
}

float VsmSunVisibility(vec3 world, vec3 normal, vec2 pixel) {
    vec4 config=vsmRow(0u);
    uint levels=uint(config.y);
    if (levels==0u) return 1.;
    vec4 pivot=vsmRow(vsmBase(0u)+5u);
    float distanceToEye=length(world-pivot.xyz);
    float lod=VsmClipmapLod(distanceToEye,config.z,vsmRow(3u));
    uint requested=uint(clamp(floor(lod),0.,float(levels-1u)));
    uint pressure=pivot.w>0. ? min(4u,VsmPageTable[21844u]) : 0u;
    uint first=min(requested+pressure,levels-1u);
    vec4 trace=vsmRow(1u), tuning=vsmRow(2u);
    VsmPlane p=vsmPlane(first,world);
    // Orient the normal towards the light, including two-sided foliage.
    uint b=vsmBase(first);
    vec3 n=mat3(vsmRow(b).xyz,vsmRow(b+1u).xyz,vsmRow(b+2u).xyz)*normal/p.units.xyz;
    if (n.z<0.) n=-n;
    VsmReceiver r=VsmReceiver(world,first,levels,p,vec2(0),0.,vec2(0),ivec2(-1));
    vsmSetSlope(r,-n.xy/max(n.z,1.e-4),tuning.x);
    float height;
    ivec2 tile;
    if (!vsmFind(r,vec2(0),height,tile)) return 1.;
    if (tile.x>=0) {
        r.tile=tile;
        vec2 texel=p.center.xy*16384.;
        r.localTexel=texel-128.*floor(min(texel/128.,vec2(127)));
        // Never extend a stencil into the next physical page. At a thin
        // edge the nearest quad may straddle sky, so try the opposite quad
        // sharing the centre texel before trusting the shading normal.
        if (abs(height)<=16.*p.units.w) {
            ivec2 cell=ivec2(floor(r.localTexel-.5));
            ivec2 other=2*ivec2(r.localTexel)-1-cell;
            cell=clamp(cell,ivec2(0),ivec2(126));
            other=clamp(other,ivec2(0),ivec2(126));
            if (vsmFitReceiver(r,cell) || (height>0. && cell!=other && vsmFitReceiver(r,other))) height=0.;
        }
    }
    float center=height>0. ? 0. : 1.;
    uint rays=uint(trace.y), steps=uint(trace.z);
    if (rays==0u || config.w==0.) return center;

    // The live producer expands requests by at most one page per side.
    vec2 scale=requested==first ? p.units.xy : vsmRow(vsmBase(requested)+4u).xy;
    float pageWidth=1./(128.*max(scale.x,scale.y));
    float limit=min(max(trace.x,distanceToEye*tuning.z),pageWidth/config.w);
    // A subtexel cone staying inside this texel cannot see a new blocker.
    // Crossing even a single virtual page edge requires a fresh lookup.
    if (tile.x>=0) {
        vec2 reach=p.units.xy*(16384.*config.w*limit);
        if (all(lessThan(abs(fract(r.localTexel)-.5)+reach,vec2(.5)))) return center;
        if (max(reach.x,reach.y)<.5) steps=min(steps,2u);
    }
    // Keep the disc and distance strata independent. Fixed screen-space
    // seeds otherwise repeat the same integration error in every history.
    vec2 jitter=vsmRow(4u).xy;
    float rotation=fract(vsmRotation(pixel)+jitter.x);
    float shift=fract(vsmRotation(pixel.yx+vec2(19.,73.))+jitter.y);
    // The largest radial stratum bounds every direction for either
    // pairing policy. Reserve a full texel for rounding at the page
    // seams. The interior condition also makes all neighbour table
    // addresses valid, even if a page itself turns out to be absent.
    bool paired=(rays&1u)==0u;
    uint strata=paired ? rays>>1u : rays;
    float outer=sqrt((float(strata)-.5)/float(strata));
    vec2 reach=p.units.xy*(16384.*config.w*limit);
    bool direct=(steps&3u)==0u && tile.x>=0 &&
                all(greaterThanEqual(p.center.xy,vec2(1./128.))) &&
                all(lessThan(p.center.xy,vec2(127./128.))) &&
                all(lessThan(reach*outer,vec2(127.)));
    uint hits=0u;
    vec2 support=vec2(3.402823e38);
    // For eight rays the original directions sorted by light-plane
    // azimuth are 0,6,5,2,1,7,4,3 before adding the pixel's rotation.
    // A cyclic permutation keeps neighbouring pixels looking towards the
    // same sector on each iteration. Radii, travel strata and drift all
    // use the original index. Hits are summed as integers and both
    // support components are reductions by min, independent of ray order.
    uint sector=uint(rotation*8.);
    for (uint j=0u; j<rays; ++j) {
        uint i=direct && rays==8u ? (0x34712560u>>(((j-sector)&7u)*4u))&7u : j;
        // Pair opposite points on even budgets. Equal travel strata for
        // both halves preserve half coverage at the centre of a straight edge.
        uint k=paired ? i>>1u : i;
        float radial;
        vec2 disc=vsmDisc(k,strata,rotation,radial);
        vec2 drift=disc*((paired && (i&1u)!=0u) ? -config.w : config.w);
        float phase=fract(shift+.41421356*float(k));
        vec2 trial=support;
        int valid=direct ? 0 : -1;
        bool blocked=false;
        if (direct) blocked=vsmSunHitPacket(r,drift,radial,limit,steps,phase,height,trial,valid);
        // Discard every provisional update on a missing page. A
        // coarser tap can change both the interval and the layer.
        if (valid<0) blocked=vsmSunHit(r,drift,radial,limit,steps,phase,height,support);
        else support=trial;
        hits+=uint(blocked);
    }
    // A single-depth page can hide the lower layer completely on some
    // rays. Infer continuous overlap only within the sampled closed disc.
    return support.x<support.y ? 0. : 1.-float(hits)/float(rays);
}

// Local lights use perspective projections. The selected face and mip must
// follow each sample, even for rays crossing a cube edge. Reconstruct the
// intersection parameter from homogeneous depth in the sampled face.
bool vsmLocalDepth(uint first, vec3 origin, vec3 drift, vec3 light, float t, out float hitTime) {
    vec3 point=origin+drift*t;
    vec3 delta=point-light;
    uint projection=first;
    if (vsmRow(vsmBase(first)+4u).w>0.) {
        vec3 d=abs(delta);
        uint axis=d.x>=d.y && d.x>=d.z ? 0u : (d.y>=d.z ? 1u : 2u);
        projection+=axis*2u+uint(delta[axis]<0.);
        if (projection>=uint(vsmRow(0u).x)) return false;
    }
    uint base=vsmBase(projection);
    mat4 m=vsmTransform(base);
    vec4 q=m*vec4(point,1.);
    if (!(q.w>0.) || isinf(q.w) || !all(greaterThanEqual(q.xyz,vec3(0))) || !all(lessThanEqual(q.xyz,vec3(q.w)))) return false;
    vec4 info=vsmRow(base+4u);
    float pixel=max(length(delta)*vsmRow(2u).y,1.e-4);
    float lod=log2(max(pixel*info.x/q.w*16384.,1.))+info.y;
    uint maxMip=info.z>0. ? uint(clamp(lod,0.,7.)) : 0u;
    for (uint mip=0u; mip<=maxMip; ++mip) {
        int dim=16384>>int(mip);
        ivec2 texel=min(ivec2(q.xy/q.w*float(dim)),ivec2(dim-1));
        ivec2 tile=vsmTile(projection,mip,texel>>7);
        if (tile.x<0) continue;
        float z=vsmDepth(tile,texel)-vsmRow(1u).w;
        vec4 start=m*vec4(origin,1.), direction=m*vec4(drift,0.);
        float numerator=z*start.w-start.z;
        float denominator=direction.z-z*direction.w;
        hitTime=numerator<=0. ? -1. : (denominator>0. ? numerator/denominator : 1.);
        return true;
    }
    return false;
}
float VsmLocalVisibility(uint index, vec3 world, vec2 pixel) {
    if (index<=uint(vsmRow(0u).y) || index>uint(vsmRow(0u).x)) return 1.;
    uint first=index-1u;
    vec3 light=vsmRow(vsmBase(first)+5u).xyz;
    vec3 toLight=light-world;
    float distanceToLight=length(toLight);
    if (!(distanceToLight>1.e-5)) return 1.;
    float center;
    if (!vsmLocalDepth(first,world,toLight,light,0.,center)) return 1.;
    uint rays=uint(vsmRow(1u).y), steps=uint(vsmRow(1u).z);
    float radius=vsmRow(2u).w;
    if (rays==0u || radius==0.) return center>0. ? 0. : 1.;
    vec3 n=toLight/distanceToLight;
    vec3 u=normalize(cross(n,abs(n.z)<.99 ? vec3(0,0,1) : vec3(1,0,0)));
    vec3 v=cross(u,n);
    float rotation=vsmRotation(pixel);
    uint hits=0u;
    for (uint i=0u; i<rays; ++i) {
        float radial;
        vec2 disk=vsmDisc(i,rays,rotation,radial)*radius;
        vec3 drift=toLight+u*disk.x+v*disk.y;
        float phase=fract(rotation+.61803399*float(i));
        float upper=1.;
        bool blocked=false;
        for (uint j=0u; j<steps; ++j) {
            vec2 t=vsmInterval(j,steps,phase);
            float h;
            if (!vsmLocalDepth(first,world,drift,light,t.x,h)) continue;
            if (h>t.y && h<=upper) { blocked=true; break; }
            upper=t.y;
        }
        if (blocked || (center>0. && center<=upper)) ++hits;
    }
    return 1.-float(hits)/float(rays);
}
)glsl";
} // namespace Maho::VirtualShadow
