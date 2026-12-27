// Adapted from Maho2 GPUDriven and VirtualShadowMap 73e19235e358,
// copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#pragma once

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

// GGX / Burley with the upstream directional albedo fit and multi-scatter
// energy compensation. The local-light sampler and sun share this exact code.
inline constexpr char UnifiedBrdf[] = R"glsl(
#define KD_BRDF_PI          3.14159265359
#define KD_BRDF_MU_FLOOR    0.115
#define KD_BRDF_ROUGH_FLOOR 0.04
#define KD_BRDF_MU_ORIGIN   0.5823369
#define KD_BRDF_MU_SCALE    2.3958879
#define KD_BRDF_ROUGH_SCALE 1.0416666

const float KDBrdfAlbedoCoef[28] = float[28](
  9.928526e-01, -5.356076e-01, -1.245853e+01, 6.316017e+01, -1.163833e+02, 9.489329e+01, -2.892851e+01,
  -3.221583e-02, 5.414014e+00, -6.364810e+00, -8.806092e+01, 2.638433e+02, -2.691116e+02, 9.382571e+01,
  1.058979e-01, -1.174569e+01, 7.760109e+01, -1.333640e+02, 2.557841e+01, 9.890849e+01, -5.707899e+01,
  -6.690795e-02, 6.931365e+00, -5.979004e+01, 1.638439e+02, -1.897573e+02, 9.251914e+01, -1.363241e+01);

float KDBrdfPow5(float Value)
{
  const float X  = 1.0 - Value;
  const float X2 = X * X;
  return X2 * X2 * X;
}

float KDBrdfGgxDistribution(float A2, float NoH)
{
  const float SafeA2  = max(A2, 1.0e-6);
  const float SafeNoH = clamp(NoH, 0.0, 0.9999);
  const float D = (SafeNoH * SafeA2 - SafeNoH) * SafeNoH + 1.0;
  return SafeA2 / (KD_BRDF_PI * D * D);
}

float KDBrdfSmithJoint(float A2, float NoV, float NoL)
{
  const float A = sqrt(max(A2, 1.0e-8));
  const float V = NoL * (NoV * (1.0 - A) + A);
  const float L = NoV * (NoL * (1.0 - A) + A);
  return 0.5 / max(V + L, 1.0e-9);
}

vec3 KDBrdfSchlick(vec3 F0, float VoH)
{
  const float Fc = KDBrdfPow5(VoH);
  return F0 + (vec3(1.0) - F0) * Fc;
}

float KDBrdfGgxDirectionalAlbedo(float NoV, float Roughness)
{
  const float Mu = clamp(NoV, KD_BRDF_MU_FLOOR, 1.0);
  const float R  = clamp(Roughness, KD_BRDF_ROUGH_FLOOR, 1.0);
  const float U  = sqrt(sqrt(Mu));
  const float A  = (U - KD_BRDF_MU_ORIGIN) * KD_BRDF_MU_SCALE;
  const float B  = (R - KD_BRDF_ROUGH_FLOOR) * KD_BRDF_ROUGH_SCALE;

  float Result = 0.0;
  float APower = 1.0;
  for (int I = 0; I < 4; ++I)
  {
    float Row = 0.0;
    for (int J = 6; J >= 0; --J)
    {
      Row = Row * B + KDBrdfAlbedoCoef[I * 7 + J];
    }
    Result += APower * Row;
    APower *= A;
  }
  return clamp(Result, 0.0, 1.0);
}

vec3 KDBrdfMultiScatterWeight(vec3 F0, float Albedo)
{
  const float SafeE = max(Albedo, 1.0e-6);
  return vec3(1.0) + F0 * ((1.0 - SafeE) / SafeE);
}

void KDBrdfEnvBrdfApprox(float Roughness, float NoV, out float OutA, out float OutB)
{
  const float R  = clamp(Roughness, 0.001, 1.0);
  const float Mu = clamp(NoV, 0.0, 1.0);
  const float Rx = R * -1.0 + 1.0;
  const float Ry = R * -0.0275 + 0.0425;
  const float Rz = R * -0.572 + 1.04;
  const float Rw = R * 0.022 - 0.04;
  const float A004 = min(Rx * Rx, exp2(-9.28 * Mu)) * Rx + Ry;
  OutA = -1.04 * A004 + Rz;
  OutB = 1.04 * A004 + Rw;
}

float KDBrdfBurleyAlbedo(float NoV, float Roughness)
{
  const float Mu   = clamp(NoV, 0.0, 1.0);
  const float R    = clamp(Roughness, 0.0, 1.0);
  const float Qv   = KDBrdfPow5(Mu);
  const float Half = R - 0.5;
  const float Mu2  = Mu * Mu;
  const float LinearTerm     = (Half / 21.0) + (R * Mu / 84.0);
  const float DerivativeTerm = Half + (R * 2.0 * Mu / 3.0);
  const float ProductTerm    = (Half * Half) / 21.0 + (2.0 * Half * R * Mu) / 84.0
    + R * R * ((Mu2 / 84.0) + ((1.0 - Mu2) * 0.5 * (11.0 / 252.0)));
  return max(1.0 + LinearTerm + Qv * (DerivativeTerm + ProductTerm), 1.0e-3);
}

float KDBrdfBurleyLobe(float NoV, float NoL, float VoH, float Roughness)
{
  const float Fd90 = 0.5 + 2.0 * VoH * VoH * Roughness;
  const float FdV  = 1.0 + (Fd90 - 1.0) * KDBrdfPow5(NoV);
  const float FdL  = 1.0 + (Fd90 - 1.0) * KDBrdfPow5(NoL);
  return (FdV * FdL) / KD_BRDF_PI;
}

struct KDUnifiedBrdfTerms
{
  vec3  Diffuse;
  vec3  Specular;
  float NdotL;
  float DirectionalAlbedo;
  float MultiScatterWeight;
  float DiffusePreservation;
};

KDUnifiedBrdfTerms KDEvaluateUnifiedBrdfTerms(vec3 BaseColor, float Roughness, float Metalness,
                                             vec3 N, vec3 V, vec3 L)
{
  KDUnifiedBrdfTerms Terms;
  Terms.Diffuse             = vec3(0.0);
  Terms.Specular            = vec3(0.0);
  Terms.NdotL               = 0.0;
  Terms.DirectionalAlbedo   = 0.0;
  Terms.MultiScatterWeight  = 1.0;
  Terms.DiffusePreservation = 1.0;

  const float NdotL = dot(N, L);
  if (!(NdotL > 0.0))
  {
    return Terms;
  }
  Terms.NdotL = NdotL;

  const float NoV  = clamp(dot(N, V), 0.0, 1.0);
  const vec3  H    = dot(V + L, V + L) > 1e-12 ? normalize(V + L) : N;
  const float NoH  = clamp(dot(N, H), 0.0, 1.0);
  const float VoH  = clamp(dot(V, H), 0.0, 1.0);
  const float R    = clamp(Roughness, KD_BRDF_ROUGH_FLOOR, 1.0);
  const float M    = clamp(Metalness, 0.0, 1.0);
  const float A2   = R * R * R * R;
  const vec3  F0   = mix(vec3(0.04), BaseColor, M);
  const vec3  F    = KDBrdfSchlick(F0, VoH);

  const float D      = KDBrdfGgxDistribution(A2, NoH);
  const float Vis    = KDBrdfSmithJoint(A2, NoV, NdotL);
  const float Albedo = KDBrdfGgxDirectionalAlbedo(NoV, R);

  const float W      = 1.0 + dot(F0, vec3(0.2126, 0.7152, 0.0722)) * ((1.0 - Albedo) / Albedo);
  Terms.DirectionalAlbedo  = Albedo;
  Terms.MultiScatterWeight = W;

  const float SingleLobe = D * Vis * NdotL;
  Terms.Specular = F * (SingleLobe * W);

  const vec3  SpecularAlbedo       = clamp(Albedo * F0, vec3(0.0), vec3(1.0));

  float EnvA = 0.0;
  float EnvB = 0.0;
  KDBrdfEnvBrdfApprox(R, NoV, EnvA, EnvB);
  const vec3  FullSpecularAlbedo   = clamp(SpecularAlbedo + EnvB * (vec3(1.0) - F0), vec3(0.0), vec3(1.0));
  Terms.DiffusePreservation        = clamp(1.0 - dot(FullSpecularAlbedo, vec3(0.2126, 0.7152, 0.0722)),
                                           0.0, 1.0);
  const float BurleyAlbedo         = KDBrdfBurleyAlbedo(NoV, R);
  const float BurleyLobe           = KDBrdfBurleyLobe(NoV, NdotL, VoH, R);
  const float DiffuseWeight        = (1.0 - M) * Terms.DiffusePreservation * NdotL
    * (BurleyLobe / BurleyAlbedo);
  Terms.Diffuse = BaseColor * DiffuseWeight;
  return Terms;
}

vec3 KDEvaluateUnifiedBrdf(vec3 BaseColor, float Roughness, float Metalness, vec3 N, vec3 V, vec3 L,
                           vec3 IncidentRadiance)
{
  const KDUnifiedBrdfTerms Terms = KDEvaluateUnifiedBrdfTerms(BaseColor, Roughness, Metalness, N, V, L);
  return (Terms.Diffuse + Terms.Specular) * IncidentRadiance;
}
)glsl";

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
vec3 KDMegaLightRadiance(MegaLight Light, vec3 WorldPos, vec3 N)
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
  if (dot(N, L) <= 0.0)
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

vec3 KDMegaLightContribution(MegaLight Light, vec3 WorldPos, vec3 N, vec3 V, vec3 BaseColor,
                             float Roughness, float Metalness)
{
  const vec3 Radiance = KDMegaLightRadiance(Light, WorldPos, N);
  if (dot(Radiance, Radiance) <= 0.0)
  {
    return vec3(0.0);
  }

  const vec3 ToLight = Light.WorldPositionInvRadius.xyz - WorldPos;
  const float ToLightLengthSq = dot(ToLight, ToLight);
  const vec3 L = (ToLightLengthSq > 1.0e-12) ? (ToLight * inversesqrt(ToLightLengthSq)) : vec3(0.0, 1.0, 0.0);
  return KDEvaluateUnifiedBrdf(BaseColor, Roughness, Metalness, N, V, L, Radiance);
}
)glsl";

} // namespace Maho::GPUDriven::LightingShaders
