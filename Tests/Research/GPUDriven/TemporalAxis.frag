#version 460
// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
// Offline horizon AO fixture. These bindings belong to the test only.
// AO_PHASES=1 samples every direction, 2 reproduces the T31 partition,
// 4 enables the T32 axis partition. There is no AO history texture.
#ifndef AO_PHASES
#define AO_PHASES 4
#endif
#if AO_PHASES != 1 && AO_PHASES != 2 && AO_PHASES != 4
#error Invalid AO_PHASES
#endif
layout(set=0,binding=0) uniform sampler2D ReverseDepth;
layout(set=0,binding=1,std140) uniform View {
    mat4 invViewProjection;
    vec2 radiusStrength;
    vec2 jitterUV;
    // Has accepted view history, same render graph, same raster projection.
    uvec3 historyChecks;
};
layout(location=0) in vec3 World;
layout(location=1) in vec3 Normal;
layout(location=0) out vec4 BentAndVisibility;

float horizonDepth(ivec2 q,ivec2 size) {
    ivec2 safe=clamp(q,ivec2(0),size-1);
    float d=texelFetch(ReverseDepth,safe,0).r;
    return mix(0.,d,all(equal(q,safe)));
}

vec4 horizonTap(ivec2 at,float d,vec2 stepUV,vec3 n,float radius2) {
    vec4 pos=invViewProjection*vec4((vec2(at)+0.5)*stepUV-1.0,d,1.0);
    vec3 delta=pos.xyz/mix(1.,pos.w,pos.w>0.)-World;
    float r2=dot(delta,delta);
    float distanceWeight=max(0.,1.-r2/radius2);
    float invDistance=inversesqrt(max(r2,1.e-12));
    float elevation=max(0.,dot(delta,n)*invDistance-0.08);
    float score=elevation*distanceWeight;
    bool valid=all(greaterThan(vec4(d,pos.w,r2,score),vec4(0.,0.,1.e-12,0.)));
    return mix(vec4(0.),vec4(delta*invDistance,score),bvec4(valid));
}

vec4 earlierPeak(vec4 a,vec4 b) {
    return mix(a,b,bvec4(b.w>a.w));
}

vec4 openSky(ivec2 pixel,vec3 n,float clipW) {
    if (!(radiusStrength.x>0.) || !(radiusStrength.y>0.)) return vec4(n,1.);
    ivec2 size=textureSize(ReverseDepth,0);
    vec2 stepUV=2./vec2(size);
    float stride=max(1.e-8,length(invViewProjection[0].xyz)*stepUV.x*clipW);
    float limit=min(radiusStrength.x/stride,128.);
    if (limit<1.) return vec4(n,1.);
    float noise=fract(52.982*fract(dot(vec2(pixel),vec2(.06711056,.00583715))));
    vec2 phase=all(equal(historyChecks,uvec3(1u))) ? jitterUV : vec2(0.);
    bool interleave=AO_PHASES==4 && phase.x!=0. && phase.y!=0.;
    int stepDir=interleave ? 4 : (AO_PHASES==1 || phase.x==0. ? 1 : 2);
    int start=stepDir==1 ? 0 : ((pixel.x^pixel.y^int(phase.x<0.))&1);
    if (interleave) start+=2*((pixel.y^(pixel.x>>1)^int(phase.y<0.))&1);
    float angle=(noise+float(start))*0.785398163;
    vec2 dir=vec2(cos(angle),sin(angle));
    float blocked=0.;
    vec3 moment=vec3(0.);
    float radius2=radiusStrength.x*radiusStrength.x;
    for (int i=start;i<8;i+=stepDir) {
        vec4 u=(vec4(0.,1.,2.,3.)+0.45+0.55*fract(noise+float(i)*0.618))/4.;
        vec4 range=max(vec4(1.),limit*u*u);
        ivec2 q0=pixel+ivec2(round(dir*range.x));
        ivec2 q1=pixel+ivec2(round(dir*range.y));
        ivec2 q2=pixel+ivec2(round(dir*range.z));
        ivec2 q3=pixel+ivec2(round(dir*range.w));
        float d0=horizonDepth(q0,size), d1=horizonDepth(q1,size);
        float d2=horizonDepth(q2,size), d3=horizonDepth(q3,size);
        vec4 nearPeak=earlierPeak(horizonTap(q0,d0,stepUV,n,radius2),
                                   horizonTap(q1,d1,stepUV,n,radius2));
        vec4 farPeak=earlierPeak(horizonTap(q2,d2,stepUV,n,radius2),
                                  horizonTap(q3,d3,stepUV,n,radius2));
        vec4 peak=earlierPeak(nearPeak,farPeak);
        blocked+=peak.w;
        moment+=peak.xyz*peak.w;
        dir=stepDir==4 ? -dir : stepDir==2 ? vec2(-dir.y,dir.x) :
            mat2(.70710678,.70710678,-.70710678,.70710678)*dir;
    }
    float visible=exp2(-radiusStrength.y*(blocked*float(stepDir)/8.));
    vec3 bent=n;
    if (blocked>0.) {
        vec3 side=moment-n*dot(n,moment);
        bent=normalize(n*(max(visible,1.e-3)*(2./3.))-side*((1.-visible)/blocked));
    }
    return vec4(bent,visible);
}

void main() {
    BentAndVisibility=openSky(ivec2(gl_FragCoord.xy),normalize(Normal),1./gl_FragCoord.w);
}
