// Adapted from Maho2 GPUDriven and VirtualShadowMap 73e19235e358,
// copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#pragma once

namespace Maho::GPUDriven::LightingShaders
{
// Maho2 GPUDrivenShaders.h: integrate exponential height density and scale
// by the fraction of the ray beyond the clear start distance. Evaluating
// from the denser endpoint and accumulating optical depth in log space
// avoids 0 * infinity on long descending rays.
inline constexpr char HeightFog[] = R"glsl(
vec3 GDApplyHeightFog(vec3 linearColor,vec3 worldPos) {
    vec4 fog=row(24u);
    if (!(fog.w>0.0)) return linearColor;
    vec3 eye=row(8u).xyz;
    vec3 toEye=eye-worldPos;
    float distanceToEye=length(toEye);
    vec3 params=row(25u).xyz;
    float rayLength=distanceToEye-params.y;
    if (!(distanceToEye>1.e-4 && rayLength>0.0) || isinf(distanceToEye)) return linearColor;
    float k=max(params.x,1.e-5);
    float h=min(eye.y,worldPos.y)-params.z;
    float dy=abs(toEye.y);
    float x=k*dy;
    float logShape=x<1.e-4
        ? log(1.0-0.5*x+x*x*(1.0/6.0))
        : log(1.0-exp(-x))-log(k)-log(dy);
    // exp(-exp(5)) is already below the smallest representable float.
    float opticalDepth=exp(min(log(fog.w)+log(rayLength)+logShape-k*h,5.0));
    float transmission=exp(-opticalDepth);
    vec3 sun=row(10u).xyz;
    vec3 inscatter=fog.rgb;
    if (any(greaterThan(sun,vec3(0)))) {
        float phase=pow(clamp(dot(toEye/distanceToEye,normalize(row(9u).xyz)),0.0,1.0),8.0);
        inscatter*=vec3(1.0)+1.5*phase*sun;
    }
    return linearColor*transmission+inscatter*(1.0-transmission);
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

// Nine real spherical harmonics convolved with the occlusion cone.
inline constexpr char Sky[] = R"glsl(
void GDSh9Basis(vec3 Direction, out float Basis[9])
{
  vec3  N = normalize(Direction);
  float X = N.x;
  float Y = N.y;
  float Z = N.z;
  Basis[0] = 0.282095;
  Basis[1] = 0.488603 * Y;
  Basis[2] = 0.488603 * Z;
  Basis[3] = 0.488603 * X;
  Basis[4] = 1.092548 * X * Y;
  Basis[5] = 1.092548 * Y * Z;
  Basis[6] = 0.315392 * (3.0 * Z * Z - 1.0);
  Basis[7] = 1.092548 * X * Z;
  Basis[8] = 0.546274 * (X * X - Y * Y);
}

vec3 GDSurfaceCacheSkyIrradiance(vec3 N)
{
  float T  = clamp(uintBitsToFloat(LightingData[23]).z, -1.0, 1.0);
  float T2 = T * T;
  float T3 = T2 * T;
  float T4 = T2 * T2;
  float KCone0 = max(0.0, 1.0 - T2);
  float KCone1 = max(0.0, 1.0 - T3);
  float KCone2 = max(0.0, 3.0 * (1.0 - T4) - 2.0 * (1.0 - T2));

  float Basis[9];
  GDSh9Basis(N, Basis);
  vec3 Accum = vec3(0.0);
  for (int Index = 0; Index < 9; ++Index)
  {
    float Scale = ((Index == 0) ? 1.0 : ((Index < 4) ? (2.0 / 3.0) : 0.25));
    float Cone  = ((Index == 0) ? KCone0 : ((Index < 4) ? KCone1 : KCone2));
    Accum += uintBitsToFloat(LightingData[13 + Index]).xyz * (Scale * Cone * Basis[Index]);
  }
  return Accum;
}
)glsl";

// Directional card lookup, 127/128 atlas addressing and anti-leak depth gate.
inline constexpr char Cards[] = R"glsl(
struct GDSurfaceCacheCard
{
  vec4  CenterExtentZ;
  vec4  WorldAxisXExtentX;
  vec4  WorldAxisYExtentY;
  vec4  WorldAxisZ;
  vec4  WorldOrigin;
  vec4  AtlasRect;
  uvec4 Meta;
};

vec4 cardRow(uint b) { return uintBitsToFloat(uvec4(CardTable[b], CardTable[b+1], CardTable[b+2], CardTable[b+3])); }
uvec4 objectRow(uint b) { return uvec4(CardSets[b], CardSets[b+1], CardSets[b+2], CardSets[b+3]); }
GDSurfaceCacheCard loadCard(uint i) {
    uint b = i * 28u;
    return GDSurfaceCacheCard(cardRow(b), cardRow(b+4u), cardRow(b+8u), cardRow(b+12u),
        cardRow(b+16u), cardRow(b+20u), uvec4(CardTable[b+24u],CardTable[b+25u],CardTable[b+26u],CardTable[b+27u]));
}
vec2 GDSurfaceCacheAtlasUv(GDSurfaceCacheCard Card, float U, float V)
{
  float EdgeX = max(Card.AtlasRect.z, 1.0);
  float EdgeY = (Card.AtlasRect.w > 0.5) ? Card.AtlasRect.w : EdgeX;
  float VirtualX = (Card.CenterExtentZ.w<=0.0 && EdgeX >= 127.5) ? 127.0 : EdgeX;
  float VirtualY = (Card.CenterExtentZ.w<=0.0 && EdgeY >= 127.5) ? 127.0 : EdgeY;
  vec2  Local = clamp(vec2(U, V) * 0.5 + 0.5, vec2(0.0), vec2(1.0));
  vec2  Texel = Card.AtlasRect.xy + vec2(0.5) + Local * vec2(VirtualX - 1.0, VirtualY - 1.0);
  return Texel / max(uintBitsToFloat(LightingData[22]).z, 1.0);
}

vec3 GDSurfaceCacheCardRadiance(vec3 WorldPos, vec3 N, out float OutWeight)
{
  OutWeight = 0.0;
  vec3  Accum = vec3(0.0);
  uint  ObjectCount = uint(max(uintBitsToFloat(LightingData[22]).y, 0.0));
  uint  CardCount   = uint(max(uintBitsToFloat(LightingData[22]).x, 0.0));
  for (uint ObjectIndex = 0u; ObjectIndex < ObjectCount; ++ObjectIndex)
  {
    // World units only. Atlas resolution must never change the coverage.
    // A custom provider may omit the conservative radius by leaving it zero.
    uint base = ObjectIndex * 20u;
    vec4 range = uintBitsToFloat(objectRow(base+4u));
    if (range.w > 0.0 && uintBitsToFloat(LightingData[22]).w <= 1.0)
    {
      vec3 delta = WorldPos - uintBitsToFloat(objectRow(base)).xyz;
      if (dot(delta,delta) > range.w * range.w) continue;
    }
    uvec4 meta = objectRow(base+8u);
    if ((meta.w & 1u) == 0u || meta.y == 0u) continue;
    vec3 Extent = range.xyz;
    uint FirstSlot = meta.z;
    for (uint Direction = 0u; Direction < 6u; ++Direction)
    {
      uint Lookup = CardSets[base+12u+Direction];
      uint First  = Lookup & 0xFFFFu;
      uint Count  = (Lookup >> 16u) & 0xFFu;
      for (uint Entry = 0u; Entry < Count; ++Entry)
      {
        uint Slot = FirstSlot + First + Entry;
        if (Slot >= CardCount)
        {
          break;
        }
        GDSurfaceCacheCard Card = loadCard(Slot);
        if ((Card.Meta.w & 3u) != 3u)
        {
          continue;
        }
        vec3  AxisX = Card.WorldAxisXExtentX.xyz;
        vec3  AxisY = Card.WorldAxisYExtentY.xyz;
        vec3  AxisZ = normalize(Card.WorldAxisZ.xyz);
        float Align = max(dot(N, AxisZ), 0.0);
        float Weight = Align * Align * Align * Align;
        if (Weight <= 0.0)
        {
          continue;
        }
        float HalfU = abs(AxisX.x) * Extent.x + abs(AxisX.y) * Extent.y + abs(AxisX.z) * Extent.z;
        float HalfV = abs(AxisY.x) * Extent.x + abs(AxisY.y) * Extent.y + abs(AxisY.z) * Extent.z;
        if (Card.CenterExtentZ.w>0.0) {
          HalfU=Card.WorldAxisXExtentX.w;
          HalfV=Card.WorldAxisYExtentY.w;
        }
        if (HalfU <= 1.0e-5 || HalfV <= 1.0e-5)
        {
          continue;
        }
        vec3  Delta = WorldPos - Card.WorldOrigin.xyz;
        float U     = dot(Delta, AxisX) / HalfU;
        float V     = dot(Delta, AxisY) / HalfV;
        if (abs(U) > 1.0 || abs(V) > 1.0)
        {
          continue;
        }
        float Thickness  = Card.CenterExtentZ.w>0.0 ? Card.CenterExtentZ.w : max(0.25 * min(HalfU, HalfV), 1.0e-3);
        float Along      = dot(Delta, AxisZ) / Thickness;
        float LocalDepth = Along * 0.5 + 0.5;
        vec2  Uv         = GDSurfaceCacheAtlasUv(Card, U, V);
        float Stored     = textureLod(CardDepth, Uv, 0.0).r;
        if (Stored >= 1.0 || abs(LocalDepth - Stored) >= uintBitsToFloat(LightingData[22]).w)
        {
          continue;
        }
        Accum += textureLod(CardRadiance, Uv, 0.0).rgb * Weight;
        OutWeight += Weight;
      }
    }
  }
  return (OutWeight > 0.0) ? (Accum / OutWeight) : vec3(0.0);
}
)glsl";

// Directional cascades from Maho2 GPUDriven. Keep the PCF taps inside
// the selected quadrant and compare each nearest depth sample separately.
inline constexpr char Cascades[] = R"glsl(
const vec2 KGDShadowPoisson[9] = vec2[9](
  vec2( 0.0000,  0.0000), vec2(-0.9420, -0.3990), vec2( 0.9456, -0.7682),
  vec2( 0.3449,  0.2939), vec2(-0.9150,  0.4571), vec2( 0.5148, -0.1299),
  vec2(-0.1906, -0.9100), vec2(-0.5316,  0.8539), vec2( 0.7552,  0.6977));
vec4 cascadeRow(int i) { return uintBitsToFloat(CascadeData[i]); }
float cascadeVisibility(vec3 world, vec3 normal) {
    vec4 settings=cascadeRow(16);
    vec4 bias=cascadeRow(17);
    vec2 texel=1.0/vec2(textureSize(CascadeDepth,0));
    for (int level=0; level<int(settings.x); ++level) {
        int i=4*level;
        mat4 light=mat4(cascadeRow(i),cascadeRow(i+1),cascadeRow(i+2),cascadeRow(i+3));
        vec3 axis=normalize(vec3(light[0].z,light[1].z,light[2].z));
        float cosine=clamp(abs(dot(normal,axis)),0.0,1.0);
        float offset=(bias.y+bias.z*float(level))*(1.0+1.5*(1.0-cosine));
        vec4 clip=light*vec4(world+normal*offset,1.0);
        if (clip.w<=1e-5) continue;
        vec3 ndc=clip.xyz/clip.w;
        if (!(all(lessThanEqual(abs(ndc.xy),vec2(.97))) && ndc.z>=0.0 && ndc.z<=1.0)) continue;
        vec2 origin=.5*vec2(level&1,level>>1);
        vec2 base=origin+(ndc.xy+1.0)*.25;
        float lit=0;
        for (int tap=0;tap<9;++tap) {
            vec2 uv=clamp(base+KGDShadowPoisson[tap]*texel,origin+.5*texel,origin+.5-.5*texel);
            lit+=ndc.z<=textureLod(CascadeDepth,uv,0).r+bias.x ? 1.0 : 0.0;
        }
        float slope=clamp(cosine*1.25+.25,0.0,1.0);
        return mix(1.0,max(lit/9.0,settings.w),slope*settings.y);
    }
    return 1.0;
}
)glsl";

// Virtual page translation, directional clipmaps and SMRT soft shadows.
inline constexpr char VirtualShadows[] = R"glsl(
const uint  VSM_PAGE_SIZE                 = 128u;
const uint  VSM_LOG2_PAGE_SIZE            = 7u;
const uint  VSM_PAGE_SIZE_MASK            = 127u;
const uint  VSM_LEVEL0_DIM_PAGES_XY       = 128u;
const uint  VSM_MAX_MIP_LEVELS            = 8u;
const uint  VSM_VIRTUAL_MAX_RESOLUTION_XY = 16384u;
const uint  VSM_RECEIVER_MASK_WORDS       = 4u;

const uint  VSM_PT_PHYS_MASK             = 0x3FFu;
const uint  VSM_PT_PHYS_Y_SHIFT          = 10u;
const uint  VSM_PT_LOD_SHIFT             = 20u;
const uint  VSM_PT_LOD_MASK              = 0x3Fu;
const uint  VSM_PT_FLAG_STATIC_CACHED    = (1u << 26u);
const uint  VSM_PT_FLAG_ALLOCATED        = (1u << 27u);
const uint  VSM_PT_FLAG_VALID_FOR_RENDER = 0x40000000u;
const uint  VSM_PT_FLAG_ANY_MIP_VALID    = 0x80000000u;

const uint  VSM_PAGE_FLAG_ALLOCATED        = (1u << 0u);
const uint  VSM_PAGE_FLAG_DYNAMIC_UNCACHED = (1u << 1u);
const uint  VSM_PAGE_FLAG_STATIC_UNCACHED  = (1u << 2u);
const uint  VSM_PAGE_FLAG_DETAIL_GEOMETRY  = (1u << 3u);

const uint  VSM_PROJ_FLAG_RECEIVER_MASK = (1u << 0u);
const uint  VSM_PROJ_FLAG_CLIPMAP       = (1u << 1u);
const uint  VSM_PROJ_FLAG_CUBE_FACE     = (1u << 2u);
const uint  VSM_PROJ_FLAG_SPOT          = (1u << 3u);

struct VsmProjection
{
  mat4  WorldToShadowUV;
  mat4  ShadowViewToClip;
  uvec4 Meta;
  vec4  Params;
  vec4  LightParams;

};

struct VsmPageEntry
{
  uvec2 PhysPage;
  uint  LodOffset;
  bool  bAnyMipValid;
  bool  bValidForRendering;
  bool  bStaticCached;
  bool  bAllocated;
};

VsmPageEntry VsmDecodePageTable(uint Packed)
{
  VsmPageEntry Result;
  Result.PhysPage = uvec2(Packed & VSM_PT_PHYS_MASK,
    (Packed >> VSM_PT_PHYS_Y_SHIFT) & VSM_PT_PHYS_MASK);
  Result.LodOffset = (Packed >> VSM_PT_LOD_SHIFT) & VSM_PT_LOD_MASK;
  Result.bAnyMipValid = (Packed & VSM_PT_FLAG_ANY_MIP_VALID) != 0u;
  Result.bValidForRendering = (Packed & VSM_PT_FLAG_VALID_FOR_RENDER) != 0u;
  Result.bStaticCached = (Packed & VSM_PT_FLAG_STATIC_CACHED) != 0u;
  Result.bAllocated = (Packed & VSM_PT_FLAG_ALLOCATED) != 0u;
  return Result;
}

uint VsmLevelPageTableOffset(uint MipLevel)
{
  uint Offset = 0u;
  for (uint Mip = 0u; Mip < MipLevel && Mip < VSM_MAX_MIP_LEVELS; ++Mip)
  {
    uint PageDim = VSM_LEVEL0_DIM_PAGES_XY >> Mip;
    Offset += PageDim * PageDim;
  }
  return Offset;
}
struct VsmShadowSample
{
  float Depth;
  uint  MipLevel;
  uvec2 VirtualTexel;
  uvec2 PhysicalTexel;
  bool  bValid;
};

VsmShadowSample VsmInitShadowSample()
{
  VsmShadowSample Result;
  Result.Depth = 0.0;
  Result.MipLevel = 0u;
  Result.VirtualTexel = uvec2(0u);
  Result.PhysicalTexel = uvec2(0u);
  Result.bValid = false;
  return Result;
}

VsmShadowSample VsmSampleVirtualShadowMap(usampler2D PhysicalPool, VsmProjection Projection,
  vec2 ShadowUv, uint MipLevel, bool bRequireRenderable)
{
  VsmShadowSample Result = VsmInitShadowSample();

  uint MaxMip = min(MipLevel, VSM_MAX_MIP_LEVELS - 1u);
  for (uint Mip = 0u; Mip <= MaxMip; ++Mip)
  {
    uint LevelDimTexels = VSM_VIRTUAL_MAX_RESOLUTION_XY >> Mip;
    vec2 AddressFloat = ShadowUv * float(LevelDimTexels);
    uvec2 VirtualTexel = uvec2(clamp(AddressFloat, vec2(0.0), vec2(float(LevelDimTexels - 1u))));
    uint PageDim = VSM_LEVEL0_DIM_PAGES_XY >> Mip;
    uvec2 Page = VirtualTexel >> VSM_LOG2_PAGE_SIZE;
    uint EntryIndex = Projection.Meta.x + VsmLevelPageTableOffset(Mip) + Page.y * PageDim + Page.x;
    if (EntryIndex < Projection.Meta.x || EntryIndex >= uint(VsmPageTable.length())) continue;
    VsmPageEntry Entry = VsmDecodePageTable(VsmPageTable[EntryIndex]);

    if (Entry.LodOffset != 0u)
    {
      continue;
    }
    bool bAcceptable = bRequireRenderable ? Entry.bValidForRendering : Entry.bAnyMipValid;
    if (!bAcceptable)
    {
      continue;
    }
    uvec2 IntraPage = VirtualTexel & VSM_PAGE_SIZE_MASK;
    if (any(greaterThanEqual(Entry.PhysPage * VSM_PAGE_SIZE + IntraPage, uvec2(textureSize(PhysicalPool, 0))))) continue;
    Result.Depth = uintBitsToFloat(texelFetch(PhysicalPool,
      ivec2(Entry.PhysPage * VSM_PAGE_SIZE + IntraPage), 0).r);
    Result.MipLevel = Mip;
    Result.VirtualTexel = VirtualTexel;
    Result.PhysicalTexel = Entry.PhysPage * VSM_PAGE_SIZE + IntraPage;
    Result.bValid = true;
    return Result;
  }
  return Result;
}

uint VsmResolveMipFromFootprint(float FootprintInLevel0Texels, bool bUseReceiverMask,
  float ResolutionLodBias, float GlobalResolutionLodBias)
{
  if (!bUseReceiverMask)
  {
    return 0u;
  }
  float Biased = 0.0;
  if (FootprintInLevel0Texels > 1.0)
  {
    Biased = log2(FootprintInLevel0Texels);
  }
  Biased += ResolutionLodBias + GlobalResolutionLodBias;
  if (Biased <= 0.0)
  {
    return 0u;
  }
  return uint(min(Biased, float(VSM_MAX_MIP_LEVELS - 1u)));
}

float VsmSampleShadowSingleTap(usampler2D PhysicalPool, VsmProjection Projection, vec3 WorldPosition,
  uint MipLevel, float Bias)
{
  vec4 ShadowClip = Projection.WorldToShadowUV * vec4(WorldPosition, 1.0);
  if (ShadowClip.w <= 0.0)
  {
    return 1.0;
  }
  vec3 ShadowUvz = ShadowClip.xyz / ShadowClip.w;
  if (any(lessThan(ShadowUvz, vec3(0.0))) || any(greaterThan(ShadowUvz, vec3(1.0))))
  {
    return 1.0;
  }
  VsmShadowSample Sample = VsmSampleVirtualShadowMap(PhysicalPool, Projection, ShadowUvz.xy, MipLevel,
    false);
  if (!Sample.bValid)
  {
    return 1.0;
  }

  return (Sample.Depth > (ShadowUvz.z + Bias)) ? 0.0 : 1.0;
}

float VsmSmrtSampleTime(uint Step, uint NumSteps, float StepOffset)
{
  if (NumSteps == 0u || Step >= NumSteps)
  {
    return 0.0;
  }
  float TimeScale = -1.0 / float(NumSteps);
  float TimeBias = 1.0 + (1.0 - StepOffset) * TimeScale;
  return exp2(TimeScale * float(Step) + TimeBias);
}

bool VsmSmrtTrace(usampler2D PhysicalPool, VsmProjection Projection, vec3 RayOrigin,
  vec3 RayDirection, float RayLength, uint NumSteps, float StepOffset, float EpsScale,
  float SlopeClamp, float Bias, uint MipLevel)
{
  const float DepthHistoryNotSet = -10000.0;
  float DepthHistory = DepthHistoryNotSet;
  float DepthHistoryTime = -1.0;
  float DepthSlope = 0.0;
  float PrevReferenceDepth = -1.0;
  float SafeSlopeClamp = (SlopeClamp > 0.0) ? SlopeClamp : 1.0;
  float SafeEpsScale = (EpsScale > 1.0) ? EpsScale : 1.0;

  for (uint Step = 0u; Step <= NumSteps; ++Step)
  {
    float SampleTime = VsmSmrtSampleTime(Step, NumSteps, StepOffset);
    vec3 SamplePosition = RayOrigin + RayDirection * (RayLength * SampleTime);
    vec4 ShadowClip = Projection.WorldToShadowUV * vec4(SamplePosition, 1.0);
    if (ShadowClip.w <= 0.0)
    {
      continue;
    }
    vec3 ShadowUvz = ShadowClip.xyz / ShadowClip.w;
    float ReferenceDepth = ShadowUvz.z;
    if (any(lessThan(ShadowUvz, vec3(0.0))) || any(greaterThan(ShadowUvz, vec3(1.0))))
    {
      continue;
    }
    VsmShadowSample Sample = VsmSampleVirtualShadowMap(PhysicalPool, Projection, ShadowUvz.xy, MipLevel, false);
    if (!Sample.bValid)
    {
      continue;
    }
    float SampleDepth = Sample.Depth;

    if (DepthHistory == DepthHistoryNotSet)
    {
      DepthHistory = SampleDepth;
      DepthHistoryTime = SampleTime;
      if (SampleDepth > (ReferenceDepth + Bias))
      {
        return true;
      }
      PrevReferenceDepth = ReferenceDepth;
      continue;
    }

    float DeltaReferenceDepth = ReferenceDepth - PrevReferenceDepth;
    float CompareTolerance = abs(DeltaReferenceDepth) * SafeEpsScale;
    bool  bBehind = (SampleDepth - ReferenceDepth) > CompareTolerance;
    float DepthForComparison = SampleDepth;
    float DeltaHistoryTime = SampleTime - DepthHistoryTime;

    if (bBehind)
    {

      DepthForComparison = DepthSlope * DeltaHistoryTime + DepthHistory;
    }
    else if (SampleDepth != DepthHistory)
    {
      // SampleTime decreases toward the receiver. Only a repeated time is singular.
      if (abs(DeltaHistoryTime) > 1.0e-9)
      {
        float Slope = (SampleDepth - DepthHistory) / DeltaHistoryTime;
        DepthSlope = clamp(Slope, -SafeSlopeClamp, SafeSlopeClamp);
      }
      DepthHistory = SampleDepth;
      DepthHistoryTime = SampleTime;
    }

    float DepthDiff = ReferenceDepth - DepthForComparison;
    float HalfCompareTolerance = 0.5 * CompareTolerance;
    if (abs(DepthDiff + HalfCompareTolerance) < HalfCompareTolerance)
    {
      return true;
    }
    PrevReferenceDepth = ReferenceDepth;
  }
  return false;
}

float VsmEvaluateSoftShadow(usampler2D PhysicalPool, VsmProjection Projection, vec3 WorldPosition,
  vec3 Normal, vec3 LightDirectionTowardLight, float FootprintRadiusWorld, uint RayCount,
  uint NumSteps, float MaxRayLength, float ExtrapolateSlope, float Seed, float Bias, uint MipLevel)
{
  const float GoldenAngle = 2.39996323;
  uint Rays = max(RayCount, 1u);
  float SafeRadius = max(FootprintRadiusWorld, 1.0e-4);
  vec3 Origin = WorldPosition + Normal * SafeRadius * 0.5;
  uint Hits = 0u;
  for (uint Index = 0u; Index < Rays; ++Index)
  {
    float Theta = GoldenAngle * float(Index);
    float NormalizedRadius = sqrt((float(Index) + 0.5) / float(Rays));
    vec3 Tangent = normalize(cross(Normal, abs(Normal.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0)));
    vec3 Bitangent = cross(Normal, Tangent);
    vec3 Offset = (Tangent * cos(Theta) + Bitangent * sin(Theta)) * (NormalizedRadius * SafeRadius);
    float StepOffset = fract(Seed + float(Index) * 0.6180339887);
    if (VsmSmrtTrace(PhysicalPool, Projection, Origin + Offset, LightDirectionTowardLight, MaxRayLength,
      NumSteps, StepOffset, 1.05, ExtrapolateSlope, Bias, MipLevel))
    {
      Hits += 1u;
    }
  }
  return 1.0 - float(Hits) / float(Rays);
}

mat4 vsmMatrix(uint i) {
    return mat4(uintBitsToFloat(ShadowData[i]),uintBitsToFloat(ShadowData[i+1u]),
                uintBitsToFloat(ShadowData[i+2u]),uintBitsToFloat(ShadowData[i+3u]));
}
VsmProjection projectionAt(uint level) {
    uint b = 4u + level * 11u;
    return VsmProjection(vsmMatrix(b),vsmMatrix(b+4u),ShadowData[b+8u],
                         uintBitsToFloat(ShadowData[b+9u]),uintBitsToFloat(ShadowData[b+10u]));
}
int GDVsmClipmapLevel(vec3 World)
{
  const int Count = int(uintBitsToFloat(ShadowData[0]).y);
  if (Count <= 0)
  {
    return -1;
  }
  const float Near   = uintBitsToFloat(ShadowData[0]).z;
  const vec3  Origin = projectionAt(0u).LightParams.xyz;
  const float Distance = length(World - Origin);
  const float Base = max(Distance, Near) / Near;
  const float Biased = floor(log2(Base) + projectionAt(0u).Params.x
    + projectionAt(0u).Params.y);
  return int(clamp(Biased, 0.0, float(Count - 1)));
}

float GDVsmFootprint(vec3 World, vec3 Pivot)
{
  const float Scale = uintBitsToFloat(ShadowData[2]).y;
  return max(length(World - Pivot) * Scale, 1.0e-4);
}

float GDVsmSeed()
{
  return fract(dot(gl_FragCoord.xy, vec2(0.7548776662, 0.5698402910)));
}

float GDVsmShadowFactor(vec3 World, vec3 Normal)
{
  if ((uint(uintBitsToFloat(ShadowData[0]).w) & 1u) == 0u)
  {
    return 1.0;
  }
  const int Level = GDVsmClipmapLevel(World);
  if (Level < 0)
  {
    return 1.0;
  }
  const VsmProjection Projection = projectionAt(uint(Level));
  const float Bias = uintBitsToFloat(ShadowData[1]).w;
  if (uintBitsToFloat(ShadowData[2]).z < 0.5)
  {

    return VsmSampleShadowSingleTap(PhysicalDepth, Projection, World, 0u, Bias);
  }
  const vec3  N           = normalize(Normal);
  const vec3  ToLight     = normalize(uintBitsToFloat(ShadowData[3]).xyz);
  const float Footprint   = GDVsmFootprint(World, projectionAt(0u).LightParams.xyz);
  const uint  Rays        = uint(max(uintBitsToFloat(ShadowData[1]).y, 1.0));
  const uint  Steps       = uint(max(uintBitsToFloat(ShadowData[1]).z, 1.0));
  const float NearLength  = max(uintBitsToFloat(ShadowData[1]).x, 1.0e-3);
  return VsmEvaluateSoftShadow(PhysicalDepth, Projection, World, N, ToLight, Footprint, Rays, Steps,
    NearLength, uintBitsToFloat(ShadowData[2]).x, GDVsmSeed(), Bias, 0u);
}

float GDVsmAmbientLift()
{
  return 0.0;
}

float GDVsmLocalLightShadow(uint Packed, vec3 World, vec3 Normal, vec3 LightPosition)
{
  if (uintBitsToFloat(ShadowData[2]).w < 0.5)
  {
    return 1.0;
  }

  if (Packed == 0u || Packed > uint(uintBitsToFloat(ShadowData[0]).x))
  {
    return 1.0;
  }
  VsmProjection Projection = projectionAt(Packed - 1u);
  if ((Projection.Meta.w & VSM_PROJ_FLAG_CUBE_FACE) != 0u) {
    vec3 d = World - LightPosition;
    vec3 a = abs(d);
    uint axis = a.x>=a.y && a.x>=a.z ? 0u : (a.y>=a.z ? 1u : 2u);
    uint face = axis*2u + uint(d[axis] < 0.0);
    if (Packed + face > uint(uintBitsToFloat(ShadowData[0]).x)) return 1.0;
    Projection = projectionAt(Packed - 1u + face);
  }
  const vec3  ToLightVector = LightPosition - World;
  const float Distance      = length(ToLightVector);
  if (Distance <= 1.0e-5)
  {
    return 1.0;
  }
  const float Bias        = uintBitsToFloat(ShadowData[1]).w;
  const vec3  N           = normalize(Normal);
  const vec3  ToLight     = ToLightVector / Distance;
  const float Footprint   = GDVsmFootprint(World, LightPosition);

  float clipW = (Projection.WorldToShadowUV * vec4(World, 1.0)).w;
  if (!(clipW > 0.0)) return 1.0;
  float texels = abs(Footprint * Projection.ShadowViewToClip[0][0] / clipW) * float(VSM_VIRTUAL_MAX_RESOLUTION_XY);
  uint Mip = VsmResolveMipFromFootprint(texels, (Projection.Meta.w & VSM_PROJ_FLAG_RECEIVER_MASK) != 0u,
                                         Projection.Params.x, Projection.Params.y);
  const float NearLength  = max(Distance * 0.5, 1.0e-3);
  if (uintBitsToFloat(ShadowData[2]).z < 0.5)
  {
    return VsmSampleShadowSingleTap(PhysicalDepth, Projection, World, Mip, Bias);
  }
  const uint Rays  = uint(max(uintBitsToFloat(ShadowData[1]).y, 1.0));
  const uint Steps = uint(max(uintBitsToFloat(ShadowData[1]).z, 1.0));
  return VsmEvaluateSoftShadow(PhysicalDepth, Projection, World, N, ToLight, Footprint, Rays, Steps,
    NearLength, uintBitsToFloat(ShadowData[2]).x, GDVsmSeed(), Bias, Mip);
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

} // namespace Maho::GPUDriven::LightingShaders
