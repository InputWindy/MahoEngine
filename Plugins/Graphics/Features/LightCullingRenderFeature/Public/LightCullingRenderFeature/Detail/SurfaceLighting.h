// Adapted from Maho2 GPUDriven and VirtualShadowMap 73e19235e358,
// copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <Material/SurfaceLighting.h>

namespace Maho::GPUDriven::LightingShaders
{
inline constexpr char Header[] = R"glsl(#version 460
#include <Maho/Parameters.glsl>
)glsl";

inline constexpr char Common[] = R"glsl(
vec4 row(uint i) { return uintBitsToFloat(LightingData[i]); }
mat4 matrixAt(uint i) { return mat4(row(i),row(i+1u),row(i+2u),row(i+3u)); }
uint sliceOf(float w) {
    return uint(clamp(floor(log(max(w,row(8u).w)/row(8u).w)*row(10u).w),0.0,23.0));
}
)glsl";

inline constexpr char Surface[] = R"glsl(
bool surfaceAt(ivec2 p, out SurfacePoint s, out bool receiveShadow) {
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
#ifdef MAHO_PROJECT_MODELS
    if (s.model == 7u) {
        s.model = coded.y & 0xffffffu;
        s.tint = vec3(0.);
        loadPayload(p);
    }
#endif
    s.ao = tintAO.w;
    s.clipW = 1.0/position.w;
    s.world = position.xyz*s.clipW;
    s.n = normalize(normal.xyz);
    vec3 view = row(8u).xyz-s.world;
    s.v = dot(view,view)>1e-12 ? normalize(view) : s.n;
    s.base = max(albedo.rgb,vec3(0.0));
    s.metal = clamp(albedo.a,0.0,1.0);
    receiveShadow = normal.w >= 0.0;
    s.rough = clamp(abs(normal.w),0.04,1.0);
    return true;
}
bool surfaceAt(ivec2 p, out SurfacePoint s) {
    bool ignored;
    return surfaceAt(p,s,ignored);
}
)glsl";

// Identical decoder and response for RIS selection, spatial reuse and
// deferred shading. Standard models never fetch project payload images.
[[nodiscard]] inline std::string SurfaceLibrary(MaterialLighting::FModels Models, MaterialLighting::EStage Stage)
{
    auto Out = MaterialLighting::Library(Models, Stage);
    if (!Models.empty())
    {
        Out += "void loadPayload(ivec2 p) {\n";
        for (std::uint32_t I = 0; I < MaterialLighting::PayloadCount(Models); ++I)
        {
            const auto Index = std::to_string(I);
            Out += "    MahoPayload[" + Index + "] = texelFetch(ModelAttribute" + Index + ",p,0);\n";
        }
        Out += "}\n";
    }
    Out += Surface;
    return Out;
}

// Common point / spot emitter with the smooth finite-radius window.
inline constexpr char Local[] = R"glsl(
struct MegaLight
{
  vec4  WorldPositionInvRadius;
  vec4  ColorFalloff;
  vec4  DirectionCosOuter;
  uvec4 Meta;
};

uvec4 lightRow(uint b) {
    return uvec4(LightTable[b], LightTable[b+1u], LightTable[b+2u], LightTable[b+3u]);
}
MegaLight loadLight(uint i) {
    uint b = i * 16u;
    return MegaLight(uintBitsToFloat(lightRow(b)), uintBitsToFloat(lightRow(b+4u)),
                     uintBitsToFloat(lightRow(b+8u)), lightRow(b+12u));
}
vec3 KDMegaLightRadiance(MegaLight Light, vec3 WorldPos, vec3 N, bool backLight)
{
  const uint LightType = Light.Meta.x;
  if (LightType > 2u)
  {
    return vec3(0.0);
  }
  const vec3  ToLight   = Light.WorldPositionInvRadius.xyz - WorldPos;
  const float InvRadius = Light.WorldPositionInvRadius.w;
  if (InvRadius > 0.0 && dot(ToLight, ToLight) * InvRadius * InvRadius >= 1.0)
  {
    return vec3(0.0);
  }
  const float Distance = length(ToLight);
  if (InvRadius > 0.0 && Distance * InvRadius >= 1.0)
  {
    return vec3(0.0);
  }
  const vec3 L = (Distance > 1.0e-5) ? (ToLight / Distance) : vec3(0.0, 1.0, 0.0);
  if (!backLight && dot(N, L) <= 0.0)
  {
    return vec3(0.0);
  }
  float Cone = 1.0;
  if (LightType == 2u)
  {
    const vec3  Axis      = normalize(Light.DirectionCosOuter.xyz);
    const float CosAngle  = dot(-L, Axis);
    const float CosOuter  = Light.DirectionCosOuter.w;
    const float InvRamp   = uintBitsToFloat(Light.Meta.z);
    Cone = clamp((CosAngle - CosOuter) * InvRamp, 0.0, 1.0);
    Cone *= Cone;
    if (Cone <= 0.0)
    {
      return vec3(0.0);
    }
  }
  float Attenuation = 1.0 / max(Distance * Distance, 1.0e-4);
  if (InvRadius > 0.0)
  {
    const float Ratio01 = Distance * InvRadius;
    const float Ratio4  = Ratio01 * Ratio01 * Ratio01 * Ratio01;
    const float Ratio   = clamp(1.0 - Ratio4, 0.0, 1.0);
    Attenuation *= Ratio * Ratio;
  }
  return Light.ColorFalloff.rgb * (Attenuation * Cone);
}

vec3 KDMegaLightContribution(MegaLight Light, SurfacePoint s)
{
  const vec3 Radiance = KDMegaLightRadiance(Light, s.world, s.n, s.model>=8u);
  if (dot(Radiance, Radiance) <= 0.0)
  {
    return vec3(0.0);
  }

  const vec3 ToLight = Light.WorldPositionInvRadius.xyz - s.world;
  const float ToLightLengthSq = dot(ToLight, ToLight);
  const vec3 L = (ToLightLengthSq > 1.0e-12) ? (ToLight * inversesqrt(ToLightLengthSq)) : vec3(0.0, 1.0, 0.0);
#ifdef MAHO_PROJECT_MODELS
  if (s.model>=8u) return ProjectDirect(s,L,Radiance);
#endif
  return KDEvaluateUnifiedBrdf(s.base, s.rough, s.metal, s.n, s.v, L, Radiance);
}
)glsl";

} // namespace Maho::GPUDriven::LightingShaders
