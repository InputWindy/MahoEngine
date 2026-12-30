// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
// Receiver helpers, page mapping and scalar fallback come from the SDK.
#include "Receiver.glsl"

bool vsmFitReceiver(inout VsmReceiver r, ivec2 cell) {
    VsmPlane p=r.plane;
    vec2 f=r.localTexel-vec2(cell)-.5;
    // The four texels share this exact grid corner, away from
    // both sampler borders. SW, SE, NE, NW -> NW, NE, SW, SE.
    vec2 uv=vec2(r.tile+cell+1)/vec2(textureSize(VsmPhysicalDepth,0));
    vec4 quad=uintBitsToFloat(textureGather(VsmPhysicalDepth,uv,0).wzxy);
    float a=quad.x,b=quad.y,c=quad.z,d=quad.w;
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

#include "Neighbours.glsl"

vec4 vsmDepthPacket(VsmReceiver r, VsmRayPages pages, vec2 drift, vec2 delta, vec4 t, inout int status) {
    ivec4 x=ivec4(floor(r.localTexel.x+delta.x*t));
    ivec4 y=ivec4(floor(r.localTexel.y+delta.y*t));
    ivec4 p=pages.packedTiles;
    // On the common straight path the atlas address is simply the
    // home page origin plus these local offsets. Keep all bitfield
    // unpacking and coordinate wrapping inside the crossing path.
    ivec4 ax=x+r.tile.x;
    ivec4 ay=y+r.tile.y;
    // The remaining points of the packet are nearer the receiver.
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
        ivec4 ids=mix(row1,row0,sameY);
        status|=ids.x|ids.y|ids.z|ids.w;
        ax=((ids&1023)<<7)|(x&127);
        ay=(((ids>>10)&1023)<<7)|(y&127);
    }
    vec4 depth=uintBitsToFloat(uvec4(
        texelFetch(VsmPhysicalDepth,ivec2(ax.x,ay.x),0).r,
        texelFetch(VsmPhysicalDepth,ivec2(ax.y,ay.y),0).r,
        texelFetch(VsmPhysicalDepth,ivec2(ax.z,ay.z),0).r,
        texelFetch(VsmPhysicalDepth,ivec2(ax.w,ay.w),0).r));
    vec4 dx=(vec4(x)+.5-r.localTexel.x)/(r.plane.units.x*16384.);
    vec4 dy=(vec4(y)+.5-r.localTexel.y)/(r.plane.units.y*16384.);
    vec4 slope=vec4(dot(r.gradient,vec2(dx.x,dy.x)),dot(r.gradient,vec2(dx.y,dy.y)),
                    dot(r.gradient,vec2(dx.z,dy.z)),dot(r.gradient,vec2(dx.w,dy.w)));
    vec4 h=(depth-r.plane.center.z-vsmRow(1u).w)/r.plane.units.z;
    h=h-slope-r.slopeBias*r.plane.units.w;
    return mix(vec4(-3.402823e38),h,greaterThan(depth,vec4(0)));
}
// Share the test and the layer state between the variable-length path
// and the fixed three packets. Always consume intervals far to near.
bool vsmAdvance4(VsmReceiver r, VsmRayPages pages, vec2 drift, vec2 delta,
                 float rise, float radial, float distanceLimit, uint steps,
                 float phase, float centerHeight, inout vec2 support, inout int status,
                 inout float upper, inout bool covered, inout float layer, uint i) {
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
    return false;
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
    if (steps==12u) {
        // Expose the three constant ranges so the compiler eliminates
        // loop bookkeeping and the last-interval test.
        if (vsmAdvance4(r,pages,drift,delta,rise,radial,distanceLimit,steps,phase,centerHeight,support,status,upper,covered,layer,0u)) return true;
        if (vsmAdvance4(r,pages,drift,delta,rise,radial,distanceLimit,steps,phase,centerHeight,support,status,upper,covered,layer,4u)) return true;
        if (vsmAdvance4(r,pages,drift,delta,rise,radial,distanceLimit,steps,phase,centerHeight,support,status,upper,covered,layer,8u)) return true;
    } else {
        for (uint i=0u;i<steps;i+=4u) {
            if (vsmAdvance4(r,pages,drift,delta,rise,radial,distanceLimit,steps,phase,centerHeight,support,status,upper,covered,layer,i)) return true;
        }
    }
    if (covered || (centerHeight>0. && centerHeight<=upper)) return true;
    if (centerHeight>upper && layer<3.402823e38 && rise>0.)
        support.x=min(support.x,layer/rise);
    return false;
}

#include "ScalarRay.glsl"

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
#ifdef RESEARCH_S10
    vec2 jitter=vsmRow(4u).xy;
    float rotation=fract(vsmRotation(pixel)+jitter.x);
    float shift=fract(vsmRotation(pixel.yx+vec2(19.,73.))+jitter.y);
#else
    vec4 controls=vsmRow(4u);
#ifdef RESEARCH_MODE
    controls.z=float(RESEARCH_MODE);
#endif
    vec2 jitter=controls.xy;
    float rotation=fract(vsmRotation(pixel)+jitter.x);
    float shift=fract(vsmRotation(pixel.yx+vec2(19.,73.))+jitter.y);
    uint frame=uint(controls.w), mode=uint(controls.z);
    bool hasPhase=any(notEqual(jitter,vec2(0)));
    uint scramble=0u;
#endif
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
#ifndef RESEARCH_S10
    if ((mode==1u || mode==2u) && hasPhase && direct && rays==8u && steps==12u) {
        // SunB visits all strata in two frames. Disc-cycle needs four.
        // Use an independent pixel permutation rather than the AO checker.
        uvec2 ij=uvec2(pixel);
        uint h=ij.x*1597334677u+ij.y*3812015801u;
        h^=h>>16u; h*=2246822519u; h^=h>>13u; h*=3266489917u; h^=h>>16u;
        scramble=h;
        if(mode==1u) {
            // Eight offsets within the half-turn of an unoriented diameter.
            // Each has a separately permuted depth stratum. No extra rays.
            uint pair=frame>>1u;
            rotation=fract(float(h&32767u)*(1./32768.)+float((pair*5u)&7u)*(1./16.));
            shift=fract(float((h>>15u)&65535u)*(1./65536.)+float((pair*3u)&7u)*(1./8.));
        }
    }
#endif
    uint sector=uint(rotation*8.);
    // A failed speculative packet reruns the full original integrator.
    // Keep fine/coarse traversal out of the 8x12 loop and eliminate
    // its per-ray control dependencies on the all-resident path.
#ifdef RESEARCH_S10
    if (direct && rays==8u && steps==12u) {
        uint count=0u;
        int valid=0;
        vec2 range=vec2(3.402823e38);
        for (uint j=0u; j<8u; ++j) {
            uint i=(0x34712560u>>(((j-sector)&7u)*4u))&7u;
            uint k=i>>1u;
            float radial;
            vec2 disc=vsmDisc(k,4u,rotation,radial);
            vec2 drift=disc*((i&1u)!=0u ? -config.w : config.w);
            float phase=fract(shift+.41421356*float(k));
            count+=uint(vsmSunHitPacket(r,drift,radial,limit,12u,phase,height,range,valid));
        }
        if(valid>=0) return range.x<range.y ? 0. : 1.-float(count)/8.;
    }
#else
    if (direct && rays==8u && steps==12u && hasPhase && mode!=8u) {
        uint count=0u;
        int valid=0;
        vec2 range=vec2(3.402823e38);
        uvec2 q=uvec2(pixel);
        uint parity=(q.x^q.y^uint(jitter.x<0.))&1u;
        // Cancel the angular bucket permutation in the parity decision.
        if(mode==1u || mode==2u) parity=((scramble>>31u)^frame^sector)&1u;
#ifdef RESEARCH_DISC_CYCLE
        // T37 counterexample. One diameter can miss an entire blocker.
        uint group=(((scramble>>31u)^frame)&1u) | ((((scramble>>30u)^(frame>>1u))&1u)<<1u);
        uint budget=mode==2u ? 2u : 4u;
        for (uint slot=0u; slot<budget; ++slot) {
            uint bin=mode==2u ? group^(slot<<2u) : ((slot<<1u)+parity-sector)&7u;
            uint i=(0x34712560u>>(bin*4u))&7u;
#else
        for (uint slot=0u; slot<4u; ++slot) {
            uint j=(slot<<1u)+parity;
            uint i=(0x34712560u>>(((j-sector)&7u)*4u))&7u;
#endif
            uint k=i>>1u;
            float radial;
            vec2 disc=vsmDisc(k,4u,rotation,radial);
            vec2 drift=disc*((i&1u)!=0u ? -config.w : config.w);
            float phase=fract(shift+.41421356*float(k));
            count+=uint(vsmSunHitPacket(r,drift,radial,limit,12u,phase,height,range,valid));
        }
#ifdef RESEARCH_DISC_CYCLE
        if(valid>=0) return range.x<range.y ? 0. : 1.-float(count)/float(budget);
#else
        if(valid>=0) return range.x<range.y ? 0. : 1.-float(count)/4.;
#endif
    }
#endif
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
