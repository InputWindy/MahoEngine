// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <LightCullingRenderFeature/Detail/SurfaceLighting.h>
#include <RDG/IRDG.h>
#include <LightCullingRenderFeature/LightParameters.h>
#include <string>
#include <type_traits>

namespace Maho::GPUDriven::LightingShaders
{
// Deterministic integer-only sample sequence shared by both ReSTIR passes.
inline constexpr char Sampling[] = R"glsl(
uint KDMegaLightsHash(uint Value)
{
  Value ^= Value >> 16u;
  Value *= 0x7FEB352Du;
  Value ^= Value >> 15u;
  Value *= 0x846CA68Bu;
  Value ^= Value >> 16u;
  return Value;
}

uint KDMegaLightsPixelSeed(uint X, uint Y, uint FrameIndex, uint Seed)
{
  uint H = KDMegaLightsHash(Seed ^ (X * 0x9E3779B9u));
  H = KDMegaLightsHash(H ^ (Y * 0x85EBCA6Bu));
  H = KDMegaLightsHash(H ^ ((FrameIndex + 1u) * 0xC2B2AE35u));
  return H;
}

uint KDMegaLightsGradientNoise(uint X, uint Y)
{
  const uint Dot = ((X * 4398u) + (Y * 383u)) & 0xFFFFu;
  return ((Dot * 251u) >> 8u) & 0xFFFFu;
}

uint KDMegaLightsRadicalInverse(uint Bits)
{
  uint V = Bits;
  V = ((V & 0x55555555u) << 1u) | ((V & 0xAAAAAAAAu) >> 1u);
  V = ((V & 0x33333333u) << 2u) | ((V & 0xCCCCCCCCu) >> 2u);
  V = ((V & 0x0F0F0F0Fu) << 4u) | ((V & 0xF0F0F0F0u) >> 4u);
  V = ((V & 0x00FF00FFu) << 8u) | ((V & 0xFF00FF00u) >> 8u);
  return (V << 16u) | (V >> 16u);
}

uint KDMegaLightsStratifiedBits(uint Seed, uint GradientNoise, uint Tap)
{
  const uint Scrambled = (Tap ^ (Seed & 0xFFFFu)) & 0xFFFFu;
  return KDMegaLightsRadicalInverse(Scrambled) ^ (((GradientNoise * 251u) & 0xFFFFu) << 16u);
}

uint KDMegaLightsCandidateIndex(uint Seed, uint Tap, uint LightCount)
{
  if (LightCount == 0u)
  {
    return 0xffffffffu;
  }
  return KDMegaLightsHash(Seed ^ (Tap * 0x9E3779B9u) ^ 0x2545F491u) % LightCount;
}

float KDMegaLightsSelection(uint Seed, uint GradientNoise, uint Tap)
{
  return float(KDMegaLightsHash(Seed ^ (Tap * 0x85EBCA6Bu) ^ (GradientNoise * 0x9E3779B9u)
    ^ 0x27220A95u) >> 8u) * (1.0 / 16777216.0);
}

const ivec2 KDMegaLightsSpiral[8] = ivec2[8](
  ivec2(1, 0), ivec2(-1, 0), ivec2(0, 1), ivec2(0, -1),
  ivec2(1, 1), ivec2(-1, 1), ivec2(1, -1), ivec2(-1, -1));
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
// 24 fog colour and density, 25 falloff, start distance, base height and ambient lift.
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

MAHO_BEGIN_SHADER_PARAMETERS(FSource)
    MAHO_READ_BUFFER(Previous)
MAHO_END_SHADER_PARAMETERS()

template<bool Reuse, std::size_t Count>
struct TMega
{
    using FPrevious = std::conditional_t<Reuse, FSource, FUnused>;
    static constexpr FShaderGroupSize GroupSize{8, 8, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FSurfaceParameters, SurfaceInputs)
        MAHO_INCLUDE_SHADER_PARAMETERS(TModelInputs<Count>, Attributes)
        MAHO_READ_BUFFER(LightTable)
        MAHO_READ_WRITE_BUFFER(LightCounters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FPrevious, SourceBuffer)
        MAHO_WRITE_BUFFER(Reservoir)
    MAHO_END_SHADER_PARAMETERS()
    using FSourceInputs = MaterialLighting::FModels;
    static std::string BuildSource(FSourceInputs Models)
    {
        return std::string(Header) + (Reuse ? "#define SPATIAL\n" : "")
        + Common + SurfaceLibrary(Models, MaterialLighting::EStage::Reservoir) + Local + Sampling + R"glsl(
void main() {
    uvec2 p=gl_GlobalInvocationID.xy;
    uvec2 extent=uvec2(textureSize(ReverseDepth,0));
    if (any(greaterThanEqual(p,extent))) return;
    uint b=(p.y*extent.x+p.x)*2u;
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
            uint origin=(uint(source.y)*extent.x+uint(source.x))*2u;
            uint entry=Previous[origin];
            uint i=entry&0xffffu;
            if (i>=config.x) continue;
            uint multiplicity=entry>>16u;
            float inverseProposal=uintBitsToFloat(Previous[origin+1u])*float(multiplicity);
#else
            uint i=KDMegaLightsCandidateIndex(seed,tap,config.x);
            float inverseProposal=float(config.x);
            ++count;
#endif
            vec3 c=KDMegaLightContribution(loadLight(i),s);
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
    // At most 4096 lights and 64 * 16 samples. No observer reads the
    // target after normalization. The weight retains full FP32 precision.
    Reservoir[b]=(chosen&0xffffu)|(count<<16u);
    Reservoir[b+1u]=floatBitsToUint(result);
}
)glsl";
    }
};

} // namespace Maho::GPUDriven::LightingShaders
