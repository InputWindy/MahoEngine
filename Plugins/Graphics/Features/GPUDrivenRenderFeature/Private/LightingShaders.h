// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include "LightingLibrary.h"
#include <RDG/IRDG.h>
#include <string>
#include <type_traits>

namespace Maho::GPUDriven::LightingShaders
{
inline constexpr char Header[] = R"glsl(#version 460
#include <Maho/Parameters.glsl>
)glsl";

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

// Rows 0..3 inverse VP, 4..7 VP, 8 eye/near, 9 sun/far, 10 radiance/log scale,
// 11..12 integer sampling settings, 13..21 sky SH, 22..23 card parameters,
// 24 fog colour and density, 25 falloff, start distance and base height.
inline constexpr std::uint32_t LightingRows = 26;
inline constexpr char Common[] = R"glsl(
vec4 row(uint i) { return uintBitsToFloat(LightingData[i]); }
mat4 matrixAt(uint i) { return mat4(row(i),row(i+1u),row(i+2u),row(i+3u)); }
uint sliceOf(float w) {
    return uint(clamp(floor(log(max(w,row(8u).w)/row(8u).w)*row(10u).w),0.0,23.0));
}
)glsl";

inline constexpr char Surface[] = R"glsl(
struct SurfacePoint {
    vec3 world;
    vec3 n;
    vec3 v;
    vec3 base;
    float rough;
    float metal;
    float clipW;
    uint model;
    vec3 emission;
    vec3 tint;
    float ao;
};
bool surfaceAt(ivec2 p, out SurfacePoint s) {
    float d = texelFetch(ReverseDepth,p,0).r;
    if (!(d > 0.0)) return false;
    vec2 ndc = (vec2(p)+0.5) * (2.0 / vec2(textureSize(ReverseDepth,0))) - 1.0;
    vec4 position = matrixAt(0u)*vec4(ndc,d,1);
    if (!(position.w > 0.0)) return false;
    vec4 normal = texelFetch(NormalRoughness,p,0);
    if (!(dot(normal.xyz,normal.xyz) > 1e-10)) return false;
    vec4 albedo = texelFetch(BaseMetal,p,0);
    uvec2 coded = texelFetch(SurfaceData,p,0).rg;
    s.model = coded.x >> 29u;
    s.emission = unpackUnorm4x8(coded.x).rgb * exp2(float((coded.x >> 24u) & 31u)-15.);
    vec4 tintAO = unpackUnorm4x8(coded.y);
    s.tint = tintAO.rgb;
    s.ao = tintAO.w;
    s.clipW = 1.0/position.w;
    s.world = position.xyz*s.clipW;
    s.n = normalize(normal.xyz);
    vec3 view = row(8u).xyz-s.world;
    s.v = dot(view,view)>1e-12 ? normalize(view) : s.n;
    s.base = max(albedo.rgb,vec3(0.0));
    s.metal = clamp(albedo.a,0.0,1.0);
    s.rough = clamp(normal.w,0.04,1.0);
    return true;
}
)glsl";

struct FCluster
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(LightingData, LightingRows)
        MAHO_READ_BUFFER(LightTable)
        MAHO_READ_WRITE_BUFFER(Cells)
        MAHO_READ_WRITE_BUFFER(LightCounters)
    MAHO_END_SHADER_PARAMETERS()
    // Same two-word header and 32-word window per froxel. Each word is a
    // bit mask, so all 1024 lights survive overlap and order is deterministic.
    static inline const auto Source = std::string(Header) + Common + R"glsl(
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
    if (i>=LightingData[11].x) return;
    uint index=i*16u;
    vec4 light=uintBitsToFloat(uvec4(LightTable[index],LightTable[index+1u],LightTable[index+2u],LightTable[index+3u]));
    float radius=1.0/light.w;
    mat4 vp=matrixAt(4u);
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
    for (uint z=sliceOf(lo);z<=sliceOf(hi);++z)
    for (uint y=first.y;y<=last.y;++y)
    for (uint x=first.x;x<=last.x;++x) assignCell((z*9u+y)*16u+x,i);
}
)glsl";
};

MAHO_BEGIN_SHADER_PARAMETERS(FSurfaceParameters)
    MAHO_UNIFORM_BUFFER(LightingData, LightingRows)
    MAHO_SAMPLED_TEXTURE_2D(BaseMetal, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(NormalRoughness, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(ReverseDepth, NearestClamp)
    MAHO_SAMPLED_UINT_TEXTURE_2D(SurfaceData, NearestClamp)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FUnused)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FSource)
    MAHO_READ_BUFFER(Previous)
MAHO_END_SHADER_PARAMETERS()

template<bool Reuse>
struct TMega
{
    using FPrevious = std::conditional_t<Reuse, FSource, FUnused>;
    static constexpr FShaderGroupSize GroupSize{8, 8, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FSurfaceParameters, SurfaceInputs)
        MAHO_READ_BUFFER(LightTable)
        MAHO_READ_WRITE_BUFFER(LightCounters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FPrevious, SourceBuffer)
        MAHO_WRITE_BUFFER(Reservoir)
    MAHO_END_SHADER_PARAMETERS()
    static inline const auto Source = std::string(Header) + (Reuse ? "#define SPATIAL\n" : "")
        + Common + UnifiedBrdf + Local + Surface + Sampling + R"glsl(
void main() {
    uvec2 p=gl_GlobalInvocationID.xy;
    uvec2 extent=uvec2(textureSize(ReverseDepth,0));
    if (any(greaterThanEqual(p,extent))) return;
    uint b=(p.y*extent.x+p.x)*4u;
    SurfacePoint s;
    uint chosen=0xffffffffu, count=0u;
    float weight=0.0, target=0.0;
    if (surfaceAt(ivec2(p),s)) {
        uvec4 config=LightingData[11];
        uint seed=KDMegaLightsPixelSeed(p.x,p.y,config.z,config.w);
        uint noise=KDMegaLightsGradientNoise(p.x,p.y);
#ifdef SPATIAL
        uint taps=LightingData[12].x, merges=0u;
#else
        uint taps=config.y;
        atomicAdd(LightCounters[5],1u);
        atomicAdd(LightCounters[6],taps);
#endif
        for (uint tap=0u;tap<taps;++tap) {
#ifdef SPATIAL
            ivec2 source=ivec2(p);
            if (tap>0u) {
                uint bits=KDMegaLightsStratifiedBits(seed,noise,tap-1u);
                int stepSize=int(LightingData[12].y*((bits%3u)+1u));
                source+=KDMegaLightsSpiral[(bits>>8u)&7u]*stepSize;
            }
            if (any(lessThan(source,ivec2(0))) || any(greaterThanEqual(source,ivec2(extent)))) continue;
            uint origin=(uint(source.y)*extent.x+uint(source.x))*4u;
            uint i=Previous[origin];
            if (i>=config.x) continue;
            uint multiplicity=Previous[origin+1u];
            float inverseProposal=uintBitsToFloat(Previous[origin+2u])*float(multiplicity);
#else
            uint i=KDMegaLightsCandidateIndex(seed,tap,config.x);
            float inverseProposal=float(config.x);
            ++count;
#endif
            vec3 c=KDMegaLightContribution(loadLight(i),s.world,s.n,s.v,s.base,s.rough,s.metal);
            float luminance=dot(c,vec3(0.2126,0.7152,0.0722));
            if (!(luminance>1e-9)) continue;
#ifdef SPATIAL
            count+=multiplicity;
            if (tap!=0u) ++merges;
#endif
            float w=luminance*inverseProposal;
            weight+=w;
            if (KDMegaLightsSelection(seed,noise,tap)*weight<w) {
                chosen=i;
                target=luminance;
            }
        }
#ifdef SPATIAL
        if (merges>0u) atomicAdd(LightCounters[8],merges);
#endif
    }
    float result=target>0.0 ? (weight/float(count))/target : 0.0;
    if (chosen!=0xffffffffu) atomicAdd(LightCounters[7],1u);
    Reservoir[b]=chosen;
    Reservoir[b+1u]=count;
    Reservoir[b+2u]=floatBitsToUint(result);
    Reservoir[b+3u]=floatBitsToUint(target);
}
)glsl";
};

MAHO_BEGIN_SHADER_PARAMETERS(FLocalInputs)
    MAHO_READ_BUFFER(LightTable)
    MAHO_READ_BUFFER(LightLists)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FCardInputs)
    MAHO_READ_BUFFER(CardTable)
    MAHO_READ_BUFFER(CardSets)
    MAHO_SAMPLED_TEXTURE_2D(CardRadiance, LinearClamp)
    MAHO_SAMPLED_TEXTURE_2D(CardDepth, NearestClamp)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FSkyInputs)
    MAHO_SAMPLED_TEXTURE_CUBE(SkyCube, LinearClamp)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FCascadeInputs)
    MAHO_UNIFORM_BUFFER(CascadeData, 18)
    MAHO_SAMPLED_TEXTURE_2D(CascadeDepth, NearestClamp)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FShadowInputs)
    MAHO_UNIFORM_BUFFER(ShadowData, 455)
    MAHO_READ_BUFFER(VsmPageTable)
    MAHO_SAMPLED_UINT_TEXTURE_2D(PhysicalDepth, NearestClamp)
MAHO_END_SHADER_PARAMETERS()

// Optional data disappears from the shader metadata as well as the source.
// An unlit background or a sun-only graph needs no substitute textures.
template<bool HasLocal, bool HasCards, bool HasShadows, bool HasSky, bool HasCascades>
struct TResolve
{
    using FLights = std::conditional_t<HasLocal, FLocalInputs, FUnused>;
    using FGi = std::conditional_t<HasCards, FCardInputs, FUnused>;
    using FSky = std::conditional_t<HasSky, FSkyInputs, FUnused>;
    using FCsm = std::conditional_t<HasCascades, FCascadeInputs, FUnused>;
    using FVsm = std::conditional_t<HasShadows, FShadowInputs, FUnused>;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FSurfaceParameters, SurfaceInputs)
        MAHO_INCLUDE_SHADER_PARAMETERS(FLights, Lights)
        MAHO_INCLUDE_SHADER_PARAMETERS(FGi, Gi)
        MAHO_INCLUDE_SHADER_PARAMETERS(FVsm, Vsm)
        MAHO_INCLUDE_SHADER_PARAMETERS(FCsm, Csm)
        MAHO_INCLUDE_SHADER_PARAMETERS(FSky, SkyInputs)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto VertexSource = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    vec2 p=vec2((gl_VertexIndex<<1)&2,gl_VertexIndex&2);
    gl_Position=vec4(p*2.0-1.0,0.0,1.0);
}
)glsl";
    static inline const auto FragmentSource = std::string(Header) + Common + Surface + UnifiedBrdf + Sky + HeightFog
        + (HasLocal ? std::string("#define DIRECT_LOCAL\n") + Local : "")
        + (HasCards ? std::string("#define INDIRECT_CARDS\n") + Cards : "")
        + (HasSky ? "#define ENVIRONMENT_CUBE\n" : "")
        + (HasCascades ? std::string("#define CASCADE_SHADOW\n") + Cascades : "")
        + (HasShadows ? std::string("#define VIRTUAL_SHADOW\n") + VirtualShadows : "")
        + R"glsl(
layout(location=0) out vec4 Color;
float ambientLift() {
#ifdef CASCADE_SHADOW
    return cascadeRow(16).z;
#else
    return 0.0;
#endif
}
float sunShadow(SurfacePoint s) {
#ifdef VIRTUAL_SHADOW
    return GDVsmShadowFactor(s.world,s.n);
#elif defined(CASCADE_SHADOW)
    return cascadeVisibility(s.world,s.n)*(1.0-.5*ambientLift());
#else
    return 1.0;
#endif
}
#ifdef DIRECT_LOCAL
vec3 directLocal(SurfacePoint s,uint i) {
    MegaLight light=loadLight(i);
    vec3 c=KDMegaLightContribution(light,s.world,s.n,s.v,s.base,s.rough,s.metal);
#ifdef VIRTUAL_SHADOW
    if (light.Meta.w!=0u && dot(c,c)>0.0)
        c*=GDVsmLocalLightShadow(light.Meta.w,s.world,s.n,light.WorldPositionInvRadius.xyz);
#endif
    return c;
}
vec3 localIrradiance(SurfacePoint s,ivec2 p) {
    uint lightCount=LightingData[11].x;
    if (LightingData[12].z!=0u) {
        uint r=4u*(uint(p.y)*uint(textureSize(ReverseDepth,0).x)+uint(p.x));
        uint i=LightLists[r];
        if (i>=lightCount) return vec3(0);
        return directLocal(s,i)*uintBitsToFloat(LightLists[r+2u]);
    }
    vec2 uv=gl_FragCoord.xy/vec2(textureSize(ReverseDepth,0));
    uvec2 xy=min(uvec2(uv*vec2(16,9)),uvec2(15,8));
    uint cell=(sliceOf(s.clipW)*9u+xy.y)*16u+xy.x;
    uint remaining=LightLists[cell*2u+1u];
    uint b=LightLists[cell*2u];
    vec3 sum=vec3(0);
    for (uint word=0u;remaining>0u && word*32u<lightCount;++word) {
        uint mask=LightLists[b+word];
        while (mask!=0u) {
            uint id=word*32u+uint(findLSB(mask));
            sum+=directLocal(s,id);
            mask &= mask-1u;
            --remaining;
        }
    }
    return sum;
}
#endif
void main() {
    ivec2 pixel=ivec2(gl_FragCoord.xy);
    SurfacePoint s;
    if (!surfaceAt(pixel,s)) { Color=vec4(0); return; }
    if (s.model == 3u) { Color=vec4(GDApplyHeightFog(s.base+s.emission,s.world),1); return; }
    vec3 incident=GDSurfaceCacheSkyIrradiance(s.n)*row(23u).y;
#ifdef INDIRECT_CARDS
    float total;
    incident+=GDSurfaceCacheCardRadiance(s.world,s.n,total)*row(23u).x;
#endif
    incident = max(incident,vec3(0))*s.ao*(1.0+ambientLift());
    vec3 c=incident*s.base*(1.0-s.metal);
    float nv=clamp(dot(s.n,s.v),0.0,1.0);
    float fresnel=.02+.98*pow(1.0-nv,5.0);
    if (s.model == 1u) c *= .15;
    if (s.model == 2u) c = incident*(s.base+vec3(.72,1,.66)*(.12*pow(1.-nv,2.)));
    if (s.model == 4u) c = mix(s.base*vec3(.06,.22,.26),incident,fresnel);
#ifdef ENVIRONMENT_CUBE
    vec3 f0=mix(vec3(0.04),s.base,s.metal);
    float grazing=pow(1.0-clamp(dot(s.n,s.v),0.0,1.0),5.0);
    vec3 F=f0+(max(vec3(1.0-s.rough),f0)-f0)*grazing;
    float lod=s.rough*float(textureQueryLevels(SkyCube)-1);
    c+=textureLod(SkyCube,reflect(-s.v,s.n),lod).rgb*F*row(23u).y*row(23u).w;
#endif
    vec3 sun=row(10u).xyz;
    if (any(greaterThan(sun,vec3(0)))) {
        float visibility = sunShadow(s);
        vec3 L = row(9u).xyz;
        float nl=clamp(dot(s.n,L),-1.0,1.0);
        vec3 h = L+s.v;
        float nh=dot(h,h)>1e-12 ? max(dot(s.n,normalize(h)),0.) : 0.;
        if (s.model == 1u) {
            float band = smoothstep(.35,.45,nl) * visibility;
            float spec=pow(nh,mix(96.,8.,s.rough))*(1.-.7*s.rough);
            c += s.base*sun*mix(s.tint,vec3(1.),band)
                + sun*spec*visibility*mix(.18,.85,s.metal)*.35
                + incident*pow(1.-nv,3.)*visibility*(.22+.45*s.metal)*.35;
        } else if (s.model == 2u) {
            float wrap=clamp((nl+.45)/1.45,0.,1.);
            float transmission=.55*pow(clamp(dot(s.v,-L),0.,1.),3.);
            c+=s.base*sun*visibility*(wrap+transmission);
        } else if (s.model == 4u) {
            c+=KDEvaluateUnifiedBrdf(vec3(.02),min(s.rough,.12),1.,s.n,s.v,L,sun*visibility);
        } else c+=KDEvaluateUnifiedBrdf(s.base,s.rough,s.metal,s.n,s.v,L,sun*visibility);
    }
#ifdef DIRECT_LOCAL
    c+=localIrradiance(s,pixel);
#endif
    Color=vec4(max(GDApplyHeightFog(c+s.emission,s.world),vec3(0)),1);
}
)glsl";
};
} // namespace Maho::GPUDriven::LightingShaders
