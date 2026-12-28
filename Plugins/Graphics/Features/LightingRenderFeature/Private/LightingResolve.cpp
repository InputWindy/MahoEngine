// Adapted from Maho2 GPUDriven and VirtualShadowMap 73e19235e358,
// copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#include <LightingRenderFeature/LightingResolve.h>
#include <LightCullingRenderFeature/Detail/SurfaceLighting.h>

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
  // A hit descends to the next node. A miss jumps over the entire subtree.
  // Empty/small indices use one range over the plain table. No truncation.
  uint nodes = LightingData[12].w, node = 0u;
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
  } while (node < nodes);
  return (OutWeight > 0.0) ? (Accum / OutWeight) : vec3(0.0);
}
)glsl";

std::string BuildFragmentSource(unsigned HasLocal, bool HasCards, bool HasSky, const char* ShadowSource,
                                MaterialLighting::FModels Models)
{
    return std::string(Header) + Common + SurfaceLibrary(Models, MaterialLighting::EStage::Deferred) + Sky + HeightFog
        + (HasLocal ? std::string("#define DIRECT_LOCAL\n") + Local : "")
        + (HasLocal == 2 ? "#define DIRECT_RESERVOIRS\n" : "")
        + (HasCards ? std::string("#define INDIRECT_CARDS\n") + Cards : "")
        + (HasSky ? "#define ENVIRONMENT_CUBE\n" : "")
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
    uint lightCount=LightingData[11].x;
#ifdef DIRECT_RESERVOIRS
        uint r=2u*(uint(p.y)*uint(textureSize(ReverseDepth,0).x)+uint(p.x));
        uint i=LightLists[r]&0xffffu;
        if (i>=lightCount) return vec3(0);
        return directLocal(s,i,receiveShadow)*uintBitsToFloat(LightLists[r+1u]);
#else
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
        if (row(26u).w > 0.0 && texelFetch(ReverseDepth,pixel,0).r == 0.0) {
            // Ray between near and far in homogeneous coordinates. This
            // also handles orthographic views and infinite far distances.
            vec2 ndc=gl_FragCoord.xy*(2.0/vec2(textureSize(ReverseDepth,0)))-1.0;
            mat4 inv=matrixAt(0u);
            vec4 b=inv*vec4(ndc,0,1), dz=inv[2];
            // Cancel the shared translation algebraically before rounding
            // the near position. A large orthographic offset can swallow dz.
            vec3 ray=normalize(b.xyz*dz.w-dz.xyz*b.w);
            Color=mix(row(27u),row(26u),0.5+0.5*ray.y);
        }
        return;
    }
    if (s.model == 3u) { Color=vec4(GDApplyHeightFog(s.base+s.emission,s.world),1); return; }
    vec3 incident=GDSurfaceCacheSkyIrradiance(s.n)*row(23u).y;
#ifdef INDIRECT_CARDS
    float total;
    if (row(23u).x > 0.0) incident+=GDSurfaceCacheCardRadiance(s.world,s.n,total)*row(23u).x;
#endif
    float ambientLift=row(25u).w;
    incident = max(incident,vec3(0))*s.ao*(1.0+ambientLift);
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
    reflected=textureLod(SkyCube,reflect(-s.v,s.n),lod).rgb*row(23u).y*row(23u).w;
    c+=reflected*F;
#endif
#ifdef MAHO_PROJECT_MODELS
    if (s.model>=8u) c=ProjectIndirect(s,incident,reflected);
#endif
    vec3 sun=row(10u).xyz;
    if (any(greaterThan(sun,vec3(0)))) {
        float visibility = (receiveShadow ? SampleDirectionalShadow(s.world,s.n,gl_FragCoord.xy) : 1.0)*(1.0-.5*ambientLift);
        vec3 L = row(9u).xyz;
        float nl=clamp(dot(s.n,L),-1.0,1.0);
        vec3 h = L+s.v;
        float nh=dot(h,h)>1e-12 ? max(dot(s.n,normalize(h)),0.) : 0.;
#ifdef MAHO_PROJECT_MODELS
        if (s.model >= 8u) c += ProjectDirect(s,L,sun)*visibility;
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
