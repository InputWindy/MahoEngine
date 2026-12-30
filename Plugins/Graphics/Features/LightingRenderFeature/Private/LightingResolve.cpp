// Adapted from Maho2 GPUDriven and VirtualShadowMap 73e19235e358,
// copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#include <LightingRenderFeature/LightingResolve.h>
#include <LightCullingRenderFeature/Detail/SurfaceLighting.h>
#include <algorithm>
#include <cmath>
#include <bit>

namespace Maho::GPUDriven::LightingShaders
{
namespace
{
// Rows 0..3 inverse VP, 4 camera/near, 5 sun/far, 6 radiance/slice scale,
// 7 light and lookup counts, 8..16 sky SH, 17..18 card data, 19..20 fog,
// 21..22 background, 23..24 optional diffuse probe grid.
struct FDeferredView
{
    FShaderMatrix4 Inverse{};
    FShaderFloat4 CameraNear{}, SunFar{}, SunRgbLog{};
    std::array<std::uint32_t, 4> Counts{};
    std::array<FShaderFloat4, 9> Sky{};
    FShaderFloat4 Gi{}, Scale{};
    FShaderFloat4 FogColorDensity{}, FogParams{};
    FShaderFloat4 BackgroundUpper{}, BackgroundLower{};
    FShaderFloat4 GridCorner{}, GridDimensions{};
};
static_assert(sizeof(FDeferredView) == LightingRows * 16);

bool Nonnegative(float V) { return V >= 0 && std::isfinite(V); }
bool Radiance(const FShaderFloat3& Value)
{
    return std::ranges::all_of(Value, Nonnegative);
}
FShaderFloat4 Extend(const FShaderFloat3& V, float W)
{
    return {V[0], V[1], V[2], W};
}
} // namespace

bool PrepareLighting(const FRenderFrameContext& Ctx, const FView& View, const FRenderViewResources& From,
    const FSurfaceLayout& Layout, const FLightList& List, const FSurfaceInputs* ReservoirSurface,
    const FIndirect& Indirect, FResources& Bind)
{
    const auto& L = *View.Lighting;
    if (!(L.AmbientLift >= 0 && L.AmbientLift <= 1) || !Radiance(L.SunRadiance)
        || !std::isfinite(L.Near) || L.Near < .001f || !std::isfinite(L.Far) || L.Far <= L.Near
        || !Radiance(L.FogColor) || !Nonnegative(L.FogDensity) || !Nonnegative(L.FogHeightFalloff)
        || !Nonnegative(L.FogStartDistance) || !std::isfinite(L.FogBaseHeight)
        || (List.Sun && View.Sun[3] > 0)) return false;
    if (ReservoirSurface)
    {
        // The reservoir already validated these exact images and computed
        // the inverse transform. A different layout or reordered MRT is invalid.
        if (!ReservoirSurface->Matches(From)
            || From.GBuffer.ShadingSignature != std::array{Layout.Signature.High, Layout.Signature.Low}) return false;
        Bind.Surface = *ReservoirSurface;
    }
    else if (!Layout.Bind(Ctx, View, From, Bind.Surface)) return false;
    FDeferredView U{};
    U.Inverse = Bind.Surface.Inverse;
    U.CameraNear = Bind.Surface.Eye;
    U.CameraNear[3] = List.Near;
    U.SunFar = {View.Sun[0], View.Sun[1], View.Sun[2], L.Far};
    U.SunRgbLog = {L.SunRadiance[0]*View.Sun[3], L.SunRadiance[1]*View.Sun[3],
                   L.SunRadiance[2]*View.Sun[3], List.SliceScale};
    if (List.Sun)
    {
        U.SunFar = Extend(List.Sun->Direction, L.Far);
        U.SunRgbLog = Extend(List.Sun->Radiance, List.SliceScale);
    }
    if (!Nonnegative(L.FogSunStrength) || !Nonnegative(L.OcclusionRadius)
        || !Nonnegative(L.OcclusionStrength)) return false;
    if (L.Panorama.IsValid())
    {
        const auto Desc = Ctx.Builder.GetTextureDesc(L.Panorama);
        if (L.Background || !Desc || !Desc->Height || Desc->Width != 2ull * Desc->Height
            || Desc->Format != ERHIFormat::R16G16B16A16_SFloat
            || !IsSampledViewColor(*Desc,{Desc->Width,Desc->Height},ERenderAlpha::Opaque)) return false;
        Bind.Panorama = L.Panorama;
        U.BackgroundUpper[3] = 1;
    }
    if (L.Background)
    {
        if (!Radiance(L.Background->Upper) || !Radiance(L.Background->Lower)) return false;
        U.BackgroundUpper = Extend(L.Background->Upper,1);
        U.BackgroundLower = Extend(L.Background->Lower,1);
    }
    U.BackgroundLower[3] = L.FogSunStrength;
    U.FogColorDensity = Extend(L.FogColor,L.FogDensity);
    U.FogParams = {L.FogHeightFalloff,L.FogStartDistance,L.FogBaseHeight,L.AmbientLift};
    U.Sky = Indirect.Sky;
    U.Scale = Indirect.Scale;
    U.Gi = Indirect.Gi;
    U.Counts = {List.Count, Indirect.LookupNodes, std::bit_cast<std::uint32_t>(L.OcclusionRadius),
                std::bit_cast<std::uint32_t>(L.OcclusionStrength)};
    Bind.CardInputs = Indirect.CardInputs;
    Bind.SkyInputs = Indirect.SkyInputs;
    Bind.Mode = 3u * Indirect.Mode + (L.Panorama.IsValid() ? 9u : 0u);
    if (L.DiffuseVolume)
    {
        const auto& V = *L.DiffuseVolume;
        if (!V.Atlas.IsValid() || !std::isfinite(V.Spacing) || V.Spacing < 1.e-6f
            || !std::ranges::all_of(V.Corner,[](float C) { return std::isfinite(C); })) return false;
        const auto D = Ctx.Builder.GetTextureDesc(V.Atlas);
        const auto [X,Y,Z] = V.Cells;
        if (X < 2 || Y < 2 || Z < 2 || !D || D->Width != 6ull*X || D->Height != std::uint64_t(Y)*Z
            || D->Format != ERHIFormat::R16G16B16A16_SFloat || D->MipLevels != 1
            || !IsSampledViewColor(*D,{D->Width,D->Height},ERenderAlpha::Opaque)) return false;
        U.GridCorner = Extend(V.Corner,1.f/V.Spacing);
        U.GridDimensions = {float(X),float(Y),float(Z),V.bApproximateReflections ? 1.f : 0.f};
        Bind.Probes = V.Atlas;
        Bind.Mode += 18;
    }
    if (List.Count)
    {
        const bool Grid = List.Buffers.LightGrid.IsValid();
        if (Grid == bool(ReservoirSurface) || Grid != (L.Path == ELightPath::Clustered)) return false;
        Bind.LocalInputs = {List.Table, Grid ? List.Buffers.LightGrid : List.Buffers.Reservoirs};
        Bind.Mode += Grid ? 1u : 2u;
    }
    Bind.View = Ctx.Builder.CreateTransientBuffer({sizeof(U), ERHIBufferUsage::Uniform,
        ERHIMemoryUsage::CpuToGpu, "GPUDriven.LightView"}, std::as_bytes(std::span(&U, 1)));
    return Bind.View.IsValid();
}

// Maho2 GPUDrivenShaders.h: integrate exponential height density and scale
// by the fraction of the ray beyond the clear start distance. Evaluating
// from the denser endpoint and accumulating optical depth in log space
// avoids 0 * infinity on long descending rays.
inline constexpr char HeightFog[] = R"glsl(
vec3 GDApplyHeightFog(vec3 linearColor,vec3 worldPos) {
    vec4 fog=row(19u);
    if (!(fog.w>0.0)) return linearColor;
    vec3 eye=row(4u).xyz;
    vec3 toEye=eye-worldPos;
    float distanceToEye=length(toEye);
    vec3 params=row(20u).xyz;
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
    vec3 sun=row(6u).xyz;
    vec3 inscatter=fog.rgb;
    if (any(greaterThan(sun,vec3(0)))) {
        float phase=pow(clamp(dot(toEye/distanceToEye,normalize(row(5u).xyz)),0.0,1.0),8.0);
        inscatter*=vec3(1.0)+row(22u).w*phase*sun;
    }
    return linearColor*transmission+inscatter*(1.0-transmission);
}
)glsl";

// Sample the local horizon rather than counting depth discontinuities.
// Reject out-of-view taps. A flat surface with a consistent normal is
// unchanged even under perspective and on slopes.
inline constexpr char Occlusion[] = R"glsl(
float GDOpenSky(ivec2 pixel,SurfacePoint s) {
    vec2 setup=row(7u).zw;
    if (!(setup.x>0.0) || !(setup.y>0.0)) return 1.0;
    ivec2 size=textureSize(ReverseDepth,0);
    vec2 stepUV=2.0/vec2(size);
    mat4 inv=matrixAt(0u);
    float stride=max(1.e-8,length(inv[0].xyz)*stepUV.x*s.clipW);
    float limit=min(setup.x/stride,128.0);
    if (limit<1.0) return 1.0;
    float noise=fract(52.982*fract(dot(vec2(pixel),vec2(.06711056,.00583715))));
    float angle=noise*0.785398163;
    vec2 dir=vec2(cos(angle),sin(angle));
    float blocked=0.0;
    for (int i=0;i<8;++i) {
        float horizon=0.0;
        for (int j=0; j<4; ++j) {
            float u=(float(j)+0.45+0.55*fract(noise+float(i)*0.618))/4.0;
            ivec2 at=pixel+ivec2(round(dir*max(1.0,limit*u*u)));
            if (any(lessThan(at,ivec2(0))) || any(greaterThanEqual(at,size))) continue;
            float d=texelFetch(ReverseDepth,at,0).r;
            if (!(d>0.0)) continue;
            vec4 pos=inv*vec4((vec2(at)+0.5)*stepUV-1.0,d,1.0);
            if (!(pos.w>0.0)) continue;
            vec3 delta=pos.xyz/pos.w-s.world;
            float r2=dot(delta,delta);
            if (r2<=1.e-12) continue;
            float distanceWeight=max(0.0,1.0-r2/(setup.x*setup.x));
            float elevation=max(0.0,dot(delta,s.n)*inversesqrt(r2)-0.08);
            horizon=max(horizon,elevation*distanceWeight);
        }
        blocked+=horizon;
        dir=mat2(0.70710678,0.70710678,-0.70710678,0.70710678)*dir;
    }
    return exp2(-setup.y*(blocked/8.0));
}
)glsl";

// Each face is a linearly-filtered XZ slice. Blend the two adjacent
// slices explicitly to avoid wrap across slab edges or other cube faces.
inline constexpr char ProbeVolume[] = R"glsl(
vec3 GDFace(vec3 p, vec3 size, float face) {
    float y=floor(p.y);
    vec2 coord=vec2(p.x+0.5+face*size.x, p.z+0.5+y*size.z);
    vec2 inv=1.0/vec2(size.x*6.0,size.z*size.y);
    vec2 stepY=vec2(0.0, min(1.0,size.y-1.0-y)*size.z);
    return mix(textureLod(DiffuseProbes,coord*inv,0).rgb,
               textureLod(DiffuseProbes,(coord+stepY)*inv,0).rgb,p.y-y);
}
vec3 GDProbeIrradiance(vec3 world,vec3 normal,vec3 n,vec3 fallback) {
    vec4 corner=row(23u);
    vec3 size=row(24u).xyz;
    vec3 at=(world-corner.xyz)*corner.w;
    vec3 border=min(at,size-at);
    float edge=min(border.x,min(border.y,border.z));
    if (!(edge>0.0)) return fallback;
    vec3 p=clamp(at-0.5+normal*0.45,vec3(0),size-1.0);
    vec3 w=n*n;
    vec3 local=GDFace(p,size,n.x<0.?1.:0.)*w.x+
               GDFace(p,size,n.y<0.?3.:2.)*w.y+
               GDFace(p,size,n.z<0.?5.:4.)*w.z;
    return mix(fallback,local,smoothstep(0.0,1.0,edge));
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
  float T  = clamp(uintBitsToFloat(LightingData[18]).z, -1.0, 1.0);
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
    Accum += uintBitsToFloat(LightingData[8 + Index]).xyz * (Scale * Cone * Basis[Index]);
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
  return Texel / max(uintBitsToFloat(LightingData[17]).z, 1.0);
}

vec3 GDSurfaceCacheCardRadiance(vec3 WorldPos, vec3 N, out float OutWeight)
{
  OutWeight = 0.0;
  vec3  Accum = vec3(0.0);
  uint  ObjectCount = uint(max(uintBitsToFloat(LightingData[17]).y, 0.0));
  uint  CardCount   = uint(max(uintBitsToFloat(LightingData[17]).x, 0.0));
  // A hit descends to the next node. A miss jumps over the entire subtree.
  // Empty/small indices use one range over the plain table. No truncation.
  uint nodes = LightingData[7].y, node = 0u;
  do
  {
    uint begin = 0u, end = ObjectCount;
    if (nodes != 0u) {
      uint offset = ObjectCount * 20u + node * 8u;
      uvec4 a = objectRow(offset), b = objectRow(offset+4u);
      ++node;
      if (any(lessThan(WorldPos,uintBitsToFloat(a.xyz))) ||
          any(greaterThan(WorldPos,uintBitsToFloat(b.xyz)))) {
          node = max(node,min(a.w,nodes));
          continue;
      }
      if (b.w == 0u || b.w > ObjectCount) continue;
      begin = b.w-1u;
      end = min(begin+8u,ObjectCount);
    }
    for (uint item = begin; item < end; ++item)
    {
      uint ObjectIndex = item;
      if (nodes != 0u) ObjectIndex = CardSets[ObjectCount*20u + nodes*8u + item];
      if (ObjectIndex >= ObjectCount) continue;
      // World units only. Atlas resolution must never change the coverage.
      // A custom provider may omit the conservative radius by leaving it zero.
      uint base = ObjectIndex * 20u;
      vec4 range = uintBitsToFloat(objectRow(base+4u));
      if (range.w > 0.0 && uintBitsToFloat(LightingData[17]).w <= 1.0)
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
          if (Stored >= 1.0 || abs(LocalDepth - Stored) >= uintBitsToFloat(LightingData[17]).w)
          {
            continue;
          }
          Accum += textureLod(CardRadiance, Uv, 0.0).rgb * Weight;
          OutWeight += Weight;
        }
      }
    }
  } while (node < nodes);
  return (OutWeight > 0.0) ? (Accum / OutWeight) : vec3(0.0);
}
)glsl";

std::string BuildSunSource(const char* ShadowSource)
{
    return std::string(Header) + Common + ShadowSource + R"glsl(
layout(location=0) out vec4 Mask;
void main() {
    ivec2 p=ivec2(gl_FragCoord.xy);
    float d=texelFetch(ReverseDepth,p,0).x;
    vec4 n=texelFetch(NormalRoughness,p,0);
    Mask=vec4(0,0,0,1);
    if (!(d>0.0 && n.w>=0.0 && dot(n.xyz,n.xyz)>1.e-10)) return;
    vec2 ndc=gl_FragCoord.xy*(2./vec2(textureSize(ReverseDepth,0)))-1.;
    vec4 pos=matrixAt(0u)*vec4(ndc,d,1.);
    if (!(pos.w>0.0)) return;
    vec3 normal=normalize(n.xyz);
    Mask=vec4(normal,SampleDirectionalShadow(pos.xyz/pos.w,normal,gl_FragCoord.xy));
}
)glsl";
}

// Joint bilateral reconstruction of scalar visibility, before the BRDF.
// Scale the plane-distance test in world units per pixel. A silhouette,
// a different layer or a nonreceiver contributes no light across an edge.
inline constexpr char SunFilter[] = R"glsl(
float GDFilteredSun(ivec2 p,SurfacePoint s) {
    float center=texelFetch(SunVisibility,p,0).w;
    ivec2 extent=textureSize(SunVisibility,0);
    vec2 dx=2./vec2(extent);
    mat4 inv=matrixAt(0u);
    float scale=max(1.e-7,length(inv[0].xyz)*dx.x*s.clipW);
    float sum=center, weight=1., variance=center*(1.-center);
    const ivec2 taps[12]=ivec2[12](ivec2(1,0),ivec2(0,1),ivec2(1,1),ivec2(1,-1),
        ivec2(2,0),ivec2(0,2),ivec2(2,2),ivec2(2,-2),ivec2(3,1),ivec2(1,-3),ivec2(1,3),ivec2(3,-1));
    for (int i=0;i<24;++i) {
        ivec2 delta=taps[i>>1]*((i&1)==0 ? 1 : -1);
        ivec2 q=p+delta;
        if (any(lessThan(q,ivec2(0))) || any(greaterThanEqual(q,extent))) continue;
        vec4 sampleMask=texelFetch(SunVisibility,q,0);
        float angular=smoothstep(.87,.995,dot(s.n,sampleMask.xyz));
        if (angular<=0.) continue;
        vec4 r=inv*vec4((vec2(q)+.5)*dx-1.,texelFetch(ReverseDepth,q,0).x,1.);
        if (!(r.w>0.)) continue;
        vec3 v=(r.xyz/r.w-s.world)/scale;
        float h=dot(s.n,v);
        float w=angular*exp2(-.065*dot(v,v)-2.*h*h);
        float x=sampleMask.w;
        variance+=w*x*(1.-x);
        sum+=w*x;
        weight+=w;
    }
    // Keep binary contact and hard shadow edges exact.
    return mix(center,sum/weight,smoothstep(0.,.025,variance/weight));
}
)glsl";

// Diffuse only irradiance. Work before emission, specular and display conversion.
// Distances are reconstructed in world space. The centre has unit weight, so
// borders, subpixel radii and unsupported neighbours cannot lose energy.
inline constexpr char SunDiffusion[] = R"glsl(
vec3 GDDiffuseSun(ivec2 p,SurfacePoint s,vec3 L,float center,vec4 profile) {
    vec3 radius=max(profile.rgb,vec3(0));
    float extent=max(radius.r,max(radius.g,radius.b));
    if (!(profile.a>0. && extent>0.)) return vec3(0);
    ivec2 size=textureSize(SunVisibility,0);
    vec2 dx=2./vec2(size);
    mat4 inv=matrixAt(0u);
    float pixel=max(1.e-7,length(inv[0].xyz)*dx.x*s.clipW);
    if (extent<pixel*.25) return vec3(0);
    vec3 invRadius=1./max(radius,vec3(pixel*.01));
    int stepSize=int(clamp(round(extent/pixel),1.,float(max(size.x,size.y))));
    vec3 delta=vec3(0),weight=vec3(1);
    for (int j=-2;j<=2;++j) for (int i=-2;i<=2;++i) {
        if (i==0 && j==0) continue;
        ivec2 q=p+ivec2(i,j)*stepSize;
        if (any(lessThan(q,ivec2(0))) || any(greaterThanEqual(q,size))) continue;
        uvec2 tag=texelFetch(SurfaceData,q,0).rg;
        if (tag.x>>29u!=7u || (tag.y&0xffffffu)!=s.model) continue;
        vec4 m=texelFetch(SunVisibility,q,0);
        float gate=smoothstep(.15,.8,dot(s.n,m.xyz));
        if (!(gate>0.)) continue;
        float d=texelFetch(ReverseDepth,q,0).x;
        vec4 r=inv*vec4((vec2(q)+.5)*dx-1.,d,1.);
        if (!(d>0. && r.w>0.)) continue;
        vec3 v=r.xyz/r.w-s.world;
        vec3 w=gate*exp(-.5*dot(v,v)*invRadius*invRadius);
        delta+=w*(m.w*max(dot(m.xyz,L),0.)-center);
        weight+=w;
    }
    return clamp(profile.a,0.,1.)*delta/weight;
}
)glsl";

std::string ProjectTransport(MaterialLighting::FModels Models, bool Probes, bool FilterSun)
{
    std::string Reflection, Back, Diffusion;
    auto Id = MaterialLighting::FirstProjectModel;
    for (const auto& Model : Models)
    {
        const auto Case = "case " + std::to_string(Id++) + "u: ";
        if (Probes && Model.ProbeReflection) Reflection += Case + "return true;\n";
        if (!Model.BackWeight.empty()) Back += Case + "{\n" + std::string(Model.BackWeight) + "\n}\n";
        if (FilterSun && !Model.SunDiffusion.empty())
            Diffusion += Case + "{\n" + std::string(Model.SunDiffusion) + "\n}\n";
    }
    std::string Result;
    if (!Reflection.empty())
        Result += "#define PROJECT_REFLECTION\nbool GDProbeReflection(uint id) { switch(id) {\n"
            + Reflection + "} return false; }\n";
    if (!Back.empty())
        Result += "#define PROJECT_BACK\nfloat GDBackWeight(SurfacePoint s) { switch(s.model) {\n"
            + Back + "} return 0.; }\n";
    if (!Diffusion.empty())
        Result += "#define PROJECT_DIFFUSION\nvec4 GDSunProfile(SurfacePoint s) { switch(s.model) {\n"
            + Diffusion + "} return vec4(0); }\n" + SunDiffusion;
    return Result;
}

std::string BuildFragmentSource(unsigned HasLocal, bool HasCards, bool HasSky, const char* ShadowSource,
                                MaterialLighting::FModels Models, bool Panorama, bool Probes, bool FilterSun)
{
    return std::string(Header) + Common + (HasLocal == 1 ? GridSlice : "")
        + SurfaceLibrary(Models, MaterialLighting::EStage::Deferred) + Sky + HeightFog + Occlusion
        + (HasLocal ? std::string("#define DIRECT_LOCAL\n") + Local : "")
        + (HasLocal == 2 ? "#define DIRECT_RESERVOIRS\n" : "")
        + (Probes ? std::string("#define DIFFUSE_PROBES\n") + ProbeVolume : "")
        + (HasCards ? std::string("#define INDIRECT_CARDS\n") + Cards : "")
        + (HasSky ? "#define ENVIRONMENT_CUBE\n" : "")
        + (Panorama ? "#define ENVIRONMENT_PANORAMA\n" : "")
        + (FilterSun ? std::string("#define FILTER_SUN\n") + SunFilter : "")
        + ProjectTransport(Models,Probes && !HasSky,FilterSun)
        + ShadowSource
        + R"glsl(
layout(location=0) out vec4 Color;
#ifdef DIRECT_LOCAL
vec3 directLocal(SurfacePoint s,uint i,bool receiveShadow) {
    MegaLight light=loadLight(i);
    vec3 c=KDMegaLightContribution(light,s);
    if (receiveShadow && light.Meta.w!=0u && dot(c,c)>0.0)
        c*=SampleLocalShadow(light.Meta.w,s.world,gl_FragCoord.xy);
    return c;
}
vec3 localIrradiance(SurfacePoint s,ivec2 p,bool receiveShadow) {
    uint lightCount=LightingData[7].x;
#ifdef DIRECT_RESERVOIRS
        uint r=2u*(uint(p.y)*uint(textureSize(ReverseDepth,0).x)+uint(p.x));
        uint i=LightLists[r]&0xffffu;
        if (i>=lightCount) return vec3(0);
        return directLocal(s,i,receiveShadow)*uintBitsToFloat(LightLists[r+1u]);
#else
    vec2 uv=gl_FragCoord.xy/vec2(textureSize(ReverseDepth,0));
    uvec2 xy=min(uvec2(uv*vec2(16,9)),uvec2(15,8));
    uint cell=(sliceOf(s.clipW,row(4u).w,row(6u).w)*9u+xy.y)*16u+xy.x;
    uint remaining=LightLists[cell*2u+1u];
    uint b=LightLists[cell*2u];
    vec3 sum=vec3(0);
    for (uint word=0u;remaining>0u && word*32u<lightCount;++word) {
        uint mask=LightLists[b+word];
        while (mask!=0u) {
            uint id=word*32u+uint(findLSB(mask));
            sum+=directLocal(s,id,receiveShadow);
            mask &= mask-1u;
            --remaining;
        }
    }
    return sum;
#endif
}
#endif
void main() {
    ivec2 pixel=ivec2(gl_FragCoord.xy);
    SurfacePoint s;
    bool receiveShadow;
    if (!surfaceAt(pixel,s,receiveShadow)) {
        Color=vec4(0);
        if (row(21u).w > 0.0 && texelFetch(ReverseDepth,pixel,0).r == 0.0) {
            // Ray between near and far in homogeneous coordinates. This
            // also handles orthographic views and infinite far distances.
            vec2 ndc=gl_FragCoord.xy*(2.0/vec2(textureSize(ReverseDepth,0)))-1.0;
            mat4 inv=matrixAt(0u);
            vec4 b=inv*vec4(ndc,0,1), dz=inv[2];
            // Cancel the shared translation algebraically before rounding
            // the near position. A large orthographic offset can swallow dz.
            vec3 ray=normalize(b.xyz*dz.w-dz.xyz*b.w);
#ifdef ENVIRONMENT_PANORAMA
            const float pi=3.141592653589793;
            float longitude=dot(ray.xz,ray.xz)>0.0 ? atan(ray.x,-ray.z) : 0.0;
            vec2 coord=vec2(0.5+longitude/(2.0*pi),0.5+asin(clamp(ray.y,-1.0,1.0))/pi);
            // Clamp at the poles. Interpolate across the periodic longitude seam.
            float texel=1.0/float(textureSize(SkyPanorama,0).x);
            float offset=min(coord.x,1.0-coord.x)/texel;
            vec3 sky=textureLod(SkyPanorama,coord,0).rgb;
            if (offset<0.5) sky=mix(sky,textureLod(SkyPanorama,vec2(1.0-coord.x,coord.y),0).rgb,0.5-offset);
            Color=vec4(sky,1.0);
#else
            Color=vec4(mix(row(22u).rgb,row(21u).rgb,0.5+0.5*ray.y),1.0);
#endif
        }
        return;
    }
    if (s.model == 3u) { Color=vec4(GDApplyHeightFog(s.base+s.emission,s.world),1); return; }
    vec3 incident=GDSurfaceCacheSkyIrradiance(s.n);
#ifdef DIFFUSE_PROBES
    incident=GDProbeIrradiance(s.world,s.n,s.n,incident);
#endif
#ifdef PROJECT_BACK
    float transmission=clamp(GDBackWeight(s),0.,1.);
    if (transmission>0.) {
        vec3 back=GDSurfaceCacheSkyIrradiance(-s.n);
#ifdef DIFFUSE_PROBES
        back=GDProbeIrradiance(s.world,-s.n,-s.n,back);
#endif
        incident=mix(incident,back,transmission);
    }
#endif
    incident*=row(18u).y;
#ifdef INDIRECT_CARDS
    float total;
    if (row(18u).x > 0.0) incident+=GDSurfaceCacheCardRadiance(s.world,s.n,total)*row(18u).x;
#endif
    float ambientLift=row(20u).w;
    float openness=GDOpenSky(pixel,s);
    incident = max(incident,vec3(0))*s.ao*(1.0+ambientLift)*openness;
    vec3 c=incident*s.base*(1.0-s.metal), reflected=vec3(0.);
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
    reflected=textureLod(SkyCube,reflect(-s.v,s.n),lod).rgb*row(18u).y*row(18u).w;
    c+=reflected*F;
#elif defined(DIFFUSE_PROBES)
    // Low-frequency reflected radiance for a view without a specular cube.
    // Keep the probe location on the receiver side, independent of view.
    bool probeSpecular=s.model==0u;
#ifdef PROJECT_REFLECTION
    probeSpecular=probeSpecular || GDProbeReflection(s.model);
#endif
    if (row(24u).w>0.0 && probeSpecular) {
        vec3 r=reflect(-s.v,s.n);
        vec3 environment=GDProbeIrradiance(s.world,s.n,r,GDSurfaceCacheSkyIrradiance(r));
        float a,b;
        KDBrdfEnvBrdfApprox(s.rough,nv,a,b);
        vec3 f=clamp(mix(vec3(.04),s.base,s.metal)*a+b,vec3(0),vec3(1));
        reflected=max(environment,vec3(0))*row(18u).y*s.ao*(1.0+ambientLift)*openness;
        if (s.model==0u) c=mix(c,reflected,f);
    }
#endif
#ifdef MAHO_PROJECT_MODELS
    if (s.model>=8u) c=ProjectIndirect(s,incident,reflected);
#endif
    vec3 sun=row(6u).xyz;
    if (any(greaterThan(sun,vec3(0)))) {
#ifdef FILTER_SUN
        float visibility = receiveShadow ? GDFilteredSun(pixel,s) : 1.0;
#else
        float visibility = receiveShadow ? SampleDirectionalShadow(s.world,s.n,gl_FragCoord.xy) : 1.0;
#endif
        visibility*=1.0-.5*ambientLift;
        vec3 L = row(5u).xyz;
        float nl=clamp(dot(s.n,L),-1.0,1.0);
        vec3 h = L+s.v;
        float nh=dot(h,h)>1e-12 ? max(dot(s.n,normalize(h)),0.) : 0.;
#ifdef MAHO_PROJECT_MODELS
        if (s.model >= 8u) {
            vec3 direct=ProjectDirect(s,L,sun)*visibility;
#ifdef PROJECT_DIFFUSION
            vec4 profile=GDSunProfile(s);
            if (receiveShadow && profile.a>0.) {
                float lift=1.-.5*ambientLift;
                float center=visibility*max(nl,0.)/max(lift,1.e-6);
                vec3 change=GDDiffuseSun(pixel,s,L,center,profile);
                direct=max(vec3(0),direct+s.base*(1.-s.metal)*sun*(lift/KD_BRDF_PI)*change);
            }
#endif
            c+=direct;
        }
        else
#endif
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
    c+=localIrradiance(s,pixel,receiveShadow);
#endif
    Color=vec4(max(GDApplyHeightFog(c+s.emission,s.world),vec3(0)),1);
}
)glsl";
}
} // namespace Maho::GPUDriven::LightingShaders
