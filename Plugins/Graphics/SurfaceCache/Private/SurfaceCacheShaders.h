// Adapted from Maho2 SurfaceCache (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RDG/IRDG.h>
#include <string>
#include <type_traits>

namespace Maho::SurfaceCache::Detail
{
MAHO_BEGIN_SHADER_PARAMETERS(FEmpty)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FShadow)
    MAHO_SAMPLED_TEXTURE_2D(SunDepth, NearestClamp)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FNew)
    MAHO_WRITE_TEXTURE_2D(Radiance, R16G16B16A16_SFloat)
    MAHO_WRITE_TEXTURE_2D(Frames, R8_UNorm)
    MAHO_WRITE_TEXTURE_2D(Moments, R16G16_SFloat)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FInPlace)
    MAHO_READ_WRITE_TEXTURE_2D(Radiance, R16G16B16A16_SFloat)
    MAHO_READ_WRITE_TEXTURE_2D(Frames, R8_UNorm)
    MAHO_READ_WRITE_TEXTURE_2D(Moments, R16G16_SFloat)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FHistory)
    MAHO_WRITE_TEXTURE_2D(Radiance, R16G16B16A16_SFloat)
    MAHO_READ_WRITE_TEXTURE_2D(Frames, R8_UNorm)
    MAHO_READ_WRITE_TEXTURE_2D(Moments, R16G16_SFloat)
    MAHO_SAMPLED_TEXTURE_2D(Previous, LinearClamp)
MAHO_END_SHADER_PARAMETERS()

template<bool Reuse, bool Shadow, bool Bounce=false>
struct TRelight
{
    using FTemporal = std::conditional_t<Bounce,FHistory,std::conditional_t<Reuse,FInPlace,FNew>>;
    using FProjected = std::conditional_t<Shadow,FShadow,FEmpty>;
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(Lighting, 17)
        MAHO_READ_BUFFER(Cards)
        MAHO_READ_BUFFER(Work)
        MAHO_SAMPLED_TEXTURE_2D(Albedo, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(Normal, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(Emissive, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(Depth, NearestClamp)
        MAHO_INCLUDE_SHADER_PARAMETERS(FTemporal, Temporal)
        MAHO_INCLUDE_SHADER_PARAMETERS(FProjected, Projected)
    MAHO_END_SHADER_PARAMETERS()

    // Each 8x8 group owns disjoint texels. All bounce taps read the immutable
    // pre-update atlas, never the concurrently rewritten radiance image.
    static inline const std::string Source = std::string("#version 460\n#include <Maho/Parameters.glsl>\n")
        + (Reuse ? "#define REUSE\n" : "") + (Shadow ? "#define PROJECTED\n" : "")
        + (Bounce ? "#define BOUNCE\n" : "") + R"glsl(
vec4 paramsAt(uint i) { return uintBitsToFloat(Lighting[i]); }
vec4 cardAt(uint i) {
    return uintBitsToFloat(uvec4(Cards[i],Cards[i+1],Cards[i+2],Cards[i+3]));
}
vec4 lightAt(uint i) {
    return uintBitsToFloat(uvec4(Work[i],Work[i+1],Work[i+2],Work[i+3]));
}
vec3 evaluateSky(vec3 n) {
    float x=n.x,y=n.y,z=n.z;
    float b[9]=float[9](0.282095,0.488603*y,0.488603*z,0.488603*x,1.092548*x*y,
        1.092548*y*z,0.315392*(3*z*z-1),1.092548*x*z,0.546274*(x*x-y*y));
    vec3 sky=vec3(0);
    for(uint k=0u;k<9u;++k)
        sky+=paramsAt(4u+k).xyz*b[k]*(k==0u?1.0:(k<4u?2.0/3.0:0.25));
    return max(sky,vec3(0))*paramsAt(0u).w;
}
float sunVisibility(vec3 p) {
#ifdef PROJECTED
    mat4 projection=mat4(paramsAt(13u),paramsAt(14u),paramsAt(15u),paramsAt(16u));
    vec4 q=projection*vec4(p,1);
    if (q.w>0.0) {
        vec3 uvz=q.xyz/q.w;
        if (all(greaterThanEqual(uvz,vec3(0))) && all(lessThanEqual(uvz,vec3(1))))
            return textureLod(SunDepth,uvz.xy,0.0).r>uvz.z+paramsAt(1u).w ? 0.0 : 1.0;
    }
#endif
    return 1.0;
}
vec3 localLights(vec3 p,vec3 n) {
    vec3 sum=vec3(0);
    for(uint i=0u;i<Lighting[3].x;++i) {
        vec4 center=lightAt(i*12u);
        vec3 v=center.xyz-p;
        float d2=dot(v,v);
        float x=d2/(center.w*center.w);
        if(x>=1.0 || d2<1e-12) continue;
        vec3 l=v*inversesqrt(d2);
        vec4 rgb=lightAt(i*12u+4u);
        vec4 axis=lightAt(i*12u+8u);
        float a=1.0-x*x;
        float cone=rgb.w<=-1.0?1.0:clamp((dot(-l,axis.xyz)-rgb.w)/(axis.w-rgb.w),0.0,1.0);
        sum+=rgb.xyz*(max(dot(l,n),0.0)*a*a*cone*cone/(1.0+d2));
    }
    return sum;
}
#ifdef BOUNCE
vec3 bounce(uint first,uint count,vec3 p,vec3 n,float distanceToProbe) {
    vec3 tangent=normalize(cross(n,abs(n.y)<0.9?vec3(0,1,0):vec3(1,0,0)));
    vec3 bitangent=cross(n,tangent);
    vec3 accum=vec3(0);
    float weights=0.0;
    for(int tap=0;tap<4;++tap) {
        float phi=(float(tap)+fract(float(Lighting[3].w)*0.618033989))*1.570796327;
        vec3 origin=p+distanceToProbe*(n+0.5*(tangent*cos(phi)+bitangent*sin(phi)));
        for(uint j=0u;j<min(count,8u);++j) {
            uint index=(first+j)*28u;
            vec4 x=cardAt(index+4u),y=cardAt(index+8u);
            vec3 off=origin-cardAt(index+16u).xyz;
            vec2 uv=vec2(dot(off,x.xyz)/x.w,dot(off,y.xyz)/y.w);
            if(any(greaterThan(abs(uv),vec2(1)))) continue;
            float z=dot(off,cardAt(index+12u).xyz)/cardAt(index).w*0.5+0.5;
            vec4 rect=cardAt(index+20u);
            vec2 coord=(rect.xy+0.5+(uv*0.5+0.5)*(rect.zw-1.0))/vec2(textureSize(Depth,0));
            float stored=textureLod(Depth,coord,0).r;
            if(stored>=1.0 || abs(stored-z)>=paramsAt(2u).w) continue;
            vec3 rgb=textureLod(Previous,coord,0).rgb;
            float w=max(1e-4,dot(rgb,vec3(.2126,.7152,.0722)));
            accum+=rgb*w;
            weights+=w;
        }
    }
    return weights>0.0 ? accum/weights : vec3(0);
}
#endif
void main() {
    uint t=gl_WorkGroupID.y*Lighting[3].z+gl_WorkGroupID.x;
    if (t>=Lighting[3].y) return;
    uint item=Lighting[3].x*12u+t*4u;
    uint base=Work[item]*28u;
    ivec2 local=ivec2(Work[item+1u]&65535u,Work[item+1u]>>16u)+ivec2(gl_LocalInvocationID.xy);
    vec4 rect=cardAt(base+20u);
    ivec2 texel=ivec2(rect.xy)+local;
    vec4 normal=texelFetch(Normal,texel,0);
    float depth=texelFetch(Depth,texel,0).r;
    if(normal.a<.5 || depth>=1.0) {
        imageStore(Radiance,texel,vec4(0));
        imageStore(Frames,texel,vec4(0));
        imageStore(Moments,texel,vec4(0));
        return;
    }
    vec3 n=normalize(normal.xyz*2.0-1.0);
    vec4 x=cardAt(base+4u), y=cardAt(base+8u);
    vec2 uv=(vec2(local)+0.5)*2.0/rect.zw-1.0;
    vec3 p=cardAt(base+16u).xyz + x.xyz*(uv.x*x.w) + y.xyz*(uv.y*y.w)
        + cardAt(base+12u).xyz*((depth*2.0-1.0)*cardAt(base).w);
    vec3 direct=paramsAt(1u).xyz*max(dot(n,paramsAt(0u).xyz),0.0)*sunVisibility(p)+localLights(p,n);
    vec3 incident=direct+evaluateSky(n);
#ifdef BOUNCE
    if(paramsAt(2u).y>0)
        incident+=paramsAt(2u).y*bounce(Work[item+2u],Work[item+3u],p,n,paramsAt(2u).z*x.w);
#endif
    vec4 a=texelFetch(Albedo,texel,0);
    vec3 target=(a.rgb*a.rgb*incident+texelFetch(Emissive,texel,0).rgb)*a.a;
    float lum=dot(target,vec3(.2126,.7152,.0722));
    float frames=1.0;
    vec2 moments=min(vec2(lum,lum*lum),vec2(65504));
#ifdef REUSE
    frames=min(255.0,round(imageLoad(Frames,texel).r*255.0)+1.0);
    vec2 old=imageLoad(Moments,texel).rg;
    float sigma=sqrt(max(0.0,old.y-old.x*old.x));
    float change=clamp((abs(lum-old.x)-sigma)/max(lum+old.x,1e-4),0,1);
    float alpha=max(paramsAt(2u).x,max(1.0/frames,change));
    moments=mix(old,moments,alpha);
#ifdef BOUNCE
    target=mix(texelFetch(Previous,texel,0).rgb,target,alpha);
#else
    target=mix(imageLoad(Radiance,texel).rgb,target,alpha);
#endif
#endif
    imageStore(Frames,texel,vec4(frames/255.0));
    imageStore(Moments,texel,vec4(moments,0,0));
    imageStore(Radiance,texel,vec4(clamp(target,0.0,65504.0),1));
}
)glsl";
};
} // namespace Maho::SurfaceCache::Detail
