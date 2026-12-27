// Adapted from Maho2 SurfaceCache (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
namespace Maho::SurfaceCache::Screen
{
inline constexpr char Header[] = R"glsl(#version 460
#include <Maho/Parameters.glsl>
vec4 parameterAt(int i) { return uintBitsToFloat(ScreenParams[i]); }
#define uViewport parameterAt(0)
#define uProjection parameterAt(1)
#define uCameraPosition parameterAt(2)
#define uCameraForward parameterAt(3)
#define uCameraRight parameterAt(4)
#define uCameraUp parameterAt(5)
#define uSunDirection parameterAt(6)
#define uSunColor parameterAt(7)
#define uParams parameterAt(8)
#define uFilter parameterAt(9)
#define uHistory parameterAt(10)
#define uFlags parameterAt(11)
#define uTiles parameterAt(12)
#define uProbeGrid parameterAt(13)

#define uPrevViewProj mat4(parameterAt(23),parameterAt(24),parameterAt(25),parameterAt(26))
void SurfaceCacheSh9Basis(vec3 Direction, out float Basis[9])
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
float DeviceZToLinearDepth(float DeviceZ)
{
  if (!(DeviceZ > 0.0)) { return 0.0; }
  float Near  = max(uProjection.z, 1.0e-4);
  float Far   = uProjection.w;
  float Denom = Far - Near;
  float Scale = DeviceZ + Near / Denom;
  return (Scale > 1.0e-9) ? ((Far * Near) / (Denom * Scale)) : 0.0;
}

vec3 PixelDirection(vec2 Pixel)
{
  float W    = max(uViewport.x, 1.0);
  float H    = max(uViewport.y, 1.0);
  float Tan  = max(uProjection.x, 1.0e-6);
  float Asp  = max(uProjection.y, 1.0e-6);
  float NdcX = 2.0 * (Pixel.x + 0.5) / W - 1.0;
  float NdcY = 2.0 * (Pixel.y + 0.5) / H - 1.0;
  vec3  Dir  = uCameraForward.xyz
             + uCameraRight.xyz * (NdcX * Asp * Tan)
             + uCameraUp.xyz * (-NdcY * Tan);
  return normalize(Dir);
}

vec3 PixelWorld(vec2 Pixel, float LinearDepth)
{
  vec3  Dir = PixelDirection(Pixel);
  float Cos = max(dot(Dir, uCameraForward.xyz), 1.0e-6);
  return uCameraPosition.xyz + Dir * (LinearDepth / Cos);
}

bool WorldToUv(vec3 World, out vec2 OutUv, out float OutDepth)
{
  vec3  Rel  = World - uCameraPosition.xyz;
  float Fwd  = dot(Rel, uCameraForward.xyz);
  OutUv    = vec2(0.0);
  OutDepth = 0.0;
  if (!(Fwd > 1.0e-6)) { return false; }
  float Tan  = max(uProjection.x, 1.0e-6);
  float Asp  = max(uProjection.y, 1.0e-6);
  float NdcX = dot(Rel, uCameraRight.xyz) / (Asp * Tan * Fwd);
  float NdcY = -dot(Rel, uCameraUp.xyz) / (Tan * Fwd);
  OutUv    = vec2(NdcX * 0.5 + 0.5, NdcY * 0.5 + 0.5);
  OutDepth = Fwd;
  return true;
}

float ReflectionLobeHalfAngle(float Roughness)
{
  const float E = 0.75;
  float R = max(Roughness, 0.0);
  return atan((R * R * E) / (1.0 - E));
}

vec3 SurfaceProbeSkyRadiance(vec3 Direction)
{
  float Basis[9];
  SurfaceCacheSh9Basis(Direction, Basis);
  vec3  Accum = vec3(0.0);
  if (uFlags.z > 0.5)
  {
    for (int Index = 0; Index < 9; ++Index) { Accum += parameterAt(14+Index).xyz * Basis[Index]; }
  }
  vec3  SunDir = normalize(uSunDirection.xyz);
  float Cosine = max(0.0, dot(normalize(Direction), SunDir));
  float Lobe   = pow(Cosine, max(1.0, uCameraForward.w));
  return Accum + uSunColor.rgb * Lobe;
}

vec2 OctahedronEncode(vec3 N)
{
  N.xy /= max(dot(vec3(1.0), abs(N)), 1.0e-6);
  if (N.z <= 0.0)
  {
    N.xy = (1.0 - abs(N.yx)) * vec2((N.x >= 0.0) ? 1.0 : -1.0, (N.y >= 0.0) ? 1.0 : -1.0);
  }
  return N.xy;
}

vec3 OctahedronDecode(vec2 Oct)
{
  vec3  N = vec3(Oct, 1.0 - dot(vec2(1.0), abs(Oct)));
  float T = max(-N.z, 0.0);
  N.xy += vec2((N.x >= 0.0) ? -T : T, (N.y >= 0.0) ? -T : T);
  return normalize(N);
}

vec3 OctahedronTexelToDirection(uvec2 Texel, uint Resolution)
{
  vec2 Uv = (vec2(Texel) + vec2(0.5)) / vec2(float(max(Resolution, 1u)));
  return OctahedronDecode(Uv * 2.0 - 1.0);
}

vec4 SurfaceProbeEncodeGeometry(float Depth, vec3 Normal)
{
  return vec4(Depth, OctahedronEncode(Normal) * 0.5 + 0.5, 0.0);
}

float SurfaceProbeDecodeDepth(vec4 Geometry) { return Geometry.r; }
vec3  SurfaceProbeDecodeNormal(vec4 Geometry)
{
  return OctahedronDecode(Geometry.gb * 2.0 - 1.0);
}
)glsl";
inline constexpr char Trace[] = R"glsl(float SurfaceProbeLinearDepthAt(ivec2 Pixel)
{
  ivec2 Limit = ivec2(max(uViewport.xy, vec2(1.0))) - ivec2(1);
  return DeviceZToLinearDepth(texelFetch(uSceneDepth, clamp(Pixel, ivec2(0), Limit), 0).r);
}

vec3 SurfaceProbeWorldAt(ivec2 Pixel, out float OutDepth)
{
  OutDepth = SurfaceProbeLinearDepthAt(Pixel);
  if (!(OutDepth > 0.0)) { return uCameraPosition.xyz; }
  return PixelWorld(vec2(Pixel), OutDepth);
}

vec4 SurfaceProbeTraceRung(vec3 Origin, vec3 Normal, vec3 Direction, float ProbeDepth)
{
  float MaxDistance = max(uCameraPosition.w, 0.1);
  int   Steps       = int(max(uCameraRight.w, 1.0));
  float StrideScale = max(uCameraUp.w, 1.01);
  float Thickness   = max(uSunDirection.w, 0.01);
  vec2  Extent      = max(uViewport.xy, vec2(1.0));

  vec3  Start  = Origin + Normal * max(0.01, ProbeDepth * 0.002);
  float Travel = max(0.05, ProbeDepth * 0.01);
  float Stride = max(0.05, Travel);
  bool  bPreviousInFront = (dot(Direction, Normal) < 0.0);
  for (int Step = 0; Step < Steps; ++Step)
  {
    if (!(Travel < MaxDistance)) { break; }
    vec3  Sample = Start + Direction * Travel;
    vec2  Uv;
    float RayDepth;
    if (!WorldToUv(Sample, Uv, RayDepth)) { break; }
    if (Uv.x < 0.0 || Uv.y < 0.0 || Uv.x >= 1.0 || Uv.y >= 1.0) { break; }
    ivec2 Pixel = ivec2(min(Uv * Extent, Extent - vec2(1.0)));
    float Surface = SurfaceProbeLinearDepthAt(Pixel);
    float Thick   = max(0.02, Stride * Thickness);
    bool  bBehind = (Surface > 0.0) && (RayDepth > Surface + Thick);
    if (bBehind && bPreviousInFront)
    {
      return vec4(texelFetch(uSceneColor, Pixel, 0).rgb, 1.0);
    }
    bPreviousInFront = !bBehind;
    Travel += Stride;
    Stride *= StrideScale;
  }
  return vec4(SurfaceProbeSkyRadiance(Direction), 3.0);
}

void main()
{
  uvec2 Probe = gl_WorkGroupID.xy;
  uvec2 Texel = gl_LocalInvocationID.xy;
  uint  Res   = uint(max(uParams.x, 1.0));
  uint  ProbesX = uint(max(uViewport.z, 0.0));
  uint  ProbesY = uint(max(uViewport.w, 0.0));
  if (Probe.x >= ProbesX || Probe.y >= ProbesY || Texel.x >= Res || Texel.y >= Res) { return; }

  uint  Ds      = uint(max(uParams.z, 1.0));
  vec2  Extent  = max(uViewport.xy, vec2(1.0));

  vec2  PixelF  = min(floor(vec2(Probe) * float(Ds) + float(Ds) * 0.5), Extent - vec2(1.0));
  ivec2 Pixel   = ivec2(PixelF);
  ivec2 Atlas   = ivec2(int(Probe.x * Res + Texel.x), int(Probe.y * Res + Texel.y));

  float Depth  = SurfaceProbeLinearDepthAt(Pixel);
  vec3  Normal = vec3(0.0, 1.0, 0.0);
  vec3  World  = uCameraPosition.xyz;
  if (Depth > 0.0)
  {
    World = PixelWorld(PixelF, Depth);
    int   Step = int(max(float(Ds) * 0.25, 1.0));
    float DepthL = 0.0;
    float DepthR = 0.0;
    float DepthD = 0.0;
    float DepthU = 0.0;
    vec3  Left   = SurfaceProbeWorldAt(Pixel - ivec2(Step, 0), DepthL);
    vec3  Right  = SurfaceProbeWorldAt(Pixel + ivec2(Step, 0), DepthR);
    vec3  Down   = SurfaceProbeWorldAt(Pixel - ivec2(0, Step), DepthD);
    vec3  Up     = SurfaceProbeWorldAt(Pixel + ivec2(0, Step), DepthU);
    if (DepthL > 0.0 && DepthR > 0.0 && DepthD > 0.0 && DepthU > 0.0)
    {
      vec3 Cross = cross(Right - Left, Up - Down);
      if (dot(Cross, Cross) > 1.0e-12)
      {
        Normal = normalize(Cross);

        if (dot(Normal, normalize(uCameraPosition.xyz - World)) < 0.0) { Normal = -Normal; }
      }
    }
  }

  vec3 Direction = OctahedronTexelToDirection(Texel, Res);
  vec4 Result    = (Depth > 0.0) ? SurfaceProbeTraceRung(World, Normal, Direction, Depth)
                                 : vec4(SurfaceProbeSkyRadiance(Direction), 3.0);
  imageStore(uProbeTrace, Atlas, Result);

  if (Texel.x == 0u && Texel.y == 0u)
  {
    imageStore(uProbeGeometry, ivec2(Probe),
      (Depth > 0.0) ? SurfaceProbeEncodeGeometry(Depth, Normal) : vec4(0.0));
  }
}
)glsl";
inline constexpr char Filter[] = R"glsl(float SurfaceProbeDepthWeight(float CenterDepth, float NeighborDepth, float Threshold, float Scale)
{
  float Diff = abs(NeighborDepth - CenterDepth) / max(CenterDepth, 1.0e-4);
  if (!(Diff <= max(Threshold, 1.0e-5))) { return 0.0; }
  return exp2(-max(Scale, 0.0) * Diff * Diff);
}

float SurfaceProbeNormalWeight(vec3 CenterNormal, vec3 NeighborNormal, float ThresholdDegrees)
{
  float Angle = degrees(acos(clamp(dot(CenterNormal, NeighborNormal), -1.0, 1.0)));
  float Ratio = Angle / max(ThresholdDegrees, 1.0e-3);
  return (Ratio < 1.0) ? (1.0 - Ratio) : 0.0;
}

void main()
{
  uvec2 Probe   = gl_WorkGroupID.xy;
  uvec2 Texel   = gl_LocalInvocationID.xy;
  uint  Res     = uint(max(uParams.x, 1.0));
  uint  ProbesX = uint(max(uViewport.z, 0.0));
  uint  ProbesY = uint(max(uViewport.w, 0.0));
  if (Probe.x >= ProbesX || Probe.y >= ProbesY || Texel.x >= Res || Texel.y >= Res) { return; }

  int   R          = int(Res);
  ivec2 ProbeCoord = ivec2(Probe);
  ivec2 Atlas      = ivec2(int(Probe.x) * R + int(Texel.x), int(Probe.y) * R + int(Texel.y));
  vec4  CenterGeom = imageLoad(uProbeGeometry, ProbeCoord);
  float CenterDepth = SurfaceProbeDecodeDepth(CenterGeom);
  vec3  CenterNormal = SurfaceProbeDecodeNormal(CenterGeom);
  vec3  Traced       = imageLoad(uProbeTrace, Atlas).rgb;
  vec3  Radiance     = Traced;

  if (CenterDepth > 0.0 && uFlags.x > 0.5)
  {
    int   Radius    = int(clamp(uFilter.x, 0.0, 4.0));
    vec3  Accum     = vec3(0.0);
    float WeightSum = 0.0;
    for (int OffsetY = 0; OffsetY <= 2 * Radius; ++OffsetY)
    {
      for (int OffsetX = 0; OffsetX <= 2 * Radius; ++OffsetX)
      {
        int NX = int(Probe.x) + OffsetX - Radius;
        int NY = int(Probe.y) + OffsetY - Radius;
        if (NX < 0 || NY < 0 || NX >= int(ProbesX) || NY >= int(ProbesY)) { continue; }
        vec4  NeighborGeom  = imageLoad(uProbeGeometry, ivec2(NX, NY));
        float NeighborDepth = SurfaceProbeDecodeDepth(NeighborGeom);
        if (!(NeighborDepth > 0.0)) { continue; }
        float DepthWeight = SurfaceProbeDepthWeight(CenterDepth, NeighborDepth, uFilter.w,
          uFilter.y);
        if (!(DepthWeight > 0.0)) { continue; }
        float NormalWeight = SurfaceProbeNormalWeight(CenterNormal,
          SurfaceProbeDecodeNormal(NeighborGeom), uFilter.z);
        if (!(NormalWeight > 0.0)) { continue; }
        vec2  Delta = vec2(float(OffsetX - Radius), float(OffsetY - Radius));
        float SpatialWeight = exp2(-dot(Delta, Delta));
        float Weight = DepthWeight * NormalWeight * SpatialWeight;
        if (!(Weight > 0.0)) { continue; }
        Accum += imageLoad(uProbeTrace, ivec2(NX * R + int(Texel.x), NY * R + int(Texel.y))).rgb * Weight;
        WeightSum += Weight;
      }
    }
    Radiance = (WeightSum > 1.0e-8) ? (Accum / WeightSum) : Traced;
  }

  float NextFrames=1.0;
#ifdef HAS_HISTORY
  if (uFlags.y > 0.5 && CenterDepth > 0.0)
  {
    uint Ds     = uint(max(uParams.z, 1.0));
    vec2 Extent = max(uViewport.xy, vec2(1.0));
    vec2 PixelF = min(floor(vec2(Probe) * float(Ds) + float(Ds) * 0.5), Extent - vec2(1.0));
    vec3 World  = PixelWorld(PixelF, CenterDepth);
    vec4 Clip   = uPrevViewProj * vec4(World, 1.0);
    if (Clip.w > 1.0e-6)
    {
      vec2 Uv = (Clip.xy / Clip.w) * 0.5 + 0.5;
      if (Uv.x >= 0.0 && Uv.y >= 0.0 && Uv.x < 1.0 && Uv.y < 1.0)
      {
        vec2  Previous = min(Uv * Extent, Extent - vec2(1.0));
        ivec2 PrevProbe = ivec2(min(uvec2(Previous) / Ds, uvec2(ProbesX - 1u, ProbesY - 1u)));
        vec4  PrevGeom  = texelFetch(uProbeHistoryGeometry, PrevProbe, 0);
        float PrevDepth = SurfaceProbeDecodeDepth(PrevGeom);
        if (PrevDepth > 0.0)
        {
          float RelDiff = abs(PrevDepth - CenterDepth) / max(CenterDepth, 1.0e-4);
          float Angle   = degrees(acos(clamp(
            dot(CenterNormal, SurfaceProbeDecodeNormal(PrevGeom)), -1.0, 1.0)));
          if (RelDiff <= uHistory.y && Angle <= uHistory.x)
          {
            vec4  Previous4 = imageLoad(uProbeHistoryRadiance,
              ivec2(PrevProbe.x * R + int(Texel.x), PrevProbe.y * R + int(Texel.y)));
            float Frames = Previous4.a;
            float Ceiling = max(uHistory.z, 1.0);
            float Alpha = 1.0 / min(Frames+1.0,Ceiling);
            Radiance = mix(Previous4.rgb, Radiance, Alpha);
            NextFrames = min(Frames + 1.0, Ceiling);
          }
        }
      }
    }
  }
#endif
  imageStore(uProbeRadiance, Atlas, vec4(Radiance, NextFrames));
}
)glsl";
inline constexpr char Reflect[] = R"glsl(vec3 ReflectionSkyRadiance(vec3 Direction)
{
  float Basis[9];
  SurfaceCacheSh9Basis(Direction, Basis);
  vec3 Accum = vec3(0.0);
  for (int Index = 0; Index < 9; ++Index) { Accum += parameterAt(14+Index).xyz * Basis[Index]; }
  return Accum;
}

vec3 ReflectionSkyIrradiance(vec3 Normal)
{
  float Basis[9];
  SurfaceCacheSh9Basis(Normal, Basis);
  float Bands[9];
  Bands[0] = 1.0;
  Bands[1] = 2.0 / 3.0; Bands[2] = 2.0 / 3.0; Bands[3] = 2.0 / 3.0;
  Bands[4] = 0.25; Bands[5] = 0.25; Bands[6] = 0.25; Bands[7] = 0.25; Bands[8] = 0.25;
  vec3 Accum = vec3(0.0);
  for (int Index = 0; Index < 9; ++Index)
  {
    Accum += parameterAt(14+Index).xyz * (Bands[Index] * Basis[Index]);
  }
  return Accum;
}

float ReflectionTraceWeight(float Roughness)
{
  float Trace = uSunColor.w;
  float Fade  = max(uParams.x, 1.0e-4);
  if (!(Roughness > Trace)) { return 1.0; }
  if (!(Roughness < Trace + Fade)) { return 0.0; }
  return 1.0 - (Roughness - Trace) / Fade;
}

vec3 ReflectionGgxDirection(vec3 Normal, vec3 IncomingDirection, float Roughness, float Bias, vec2 Xi)
{
  vec3  N      = normalize(Normal);
  vec3  V      = -normalize(IncomingDirection);
  vec3  Mirror = normalize(-V + N * (2.0 * dot(V, N)));
  if (dot(Mirror, Mirror) < 1.0e-8) { return N; }
  float Alpha  = max(1.0e-3, max(Roughness, Bias) * max(Roughness, Bias));
  float U1     = clamp(Xi.x, 1.0e-4, 0.9999);
  float U2     = clamp(Xi.y, 0.0, 0.9999);
  float Phi    = 6.28318530718 * U1;
  float CosT   = sqrt((1.0 - U2) / (1.0 + (Alpha * Alpha - 1.0) * U2));
  float SinT   = sqrt(max(0.0, 1.0 - CosT * CosT));
  vec3  Helper = (abs(N.z) < 0.9) ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
  vec3  Tang   = normalize(cross(Helper, N));
  vec3  Bitan  = cross(N, Tang);
  vec3  Half   = normalize(Tang * (SinT * cos(Phi)) + Bitan * (SinT * sin(Phi)) + N * CosT);
  vec3  Result = normalize(Half * (2.0 * dot(V, Half)) - V);
  return (dot(Result, Result) > 1.0e-8) ? Result : Mirror;
}

vec2 ReflectionHammersley(uint Index, uint Count)
{
  float E1 = float(Index%max(Count,1u)) / float(max(Count, 1u));
  uint  Reversed = 0u;
  uint  Value    = Index;
  for (uint Bit = 0u; Bit < 16u; ++Bit) { Reversed = (Reversed << 1u) | (Value & 1u); Value >>= 1u; }
  return vec2(E1, float(Reversed) / 65536.0);
}

vec3 ReflectionFallback(uvec2 Pixel, vec3 Normal, vec3 ReflectDirection, float Roughness)
{
  vec3  Accum     = vec3(0.0);
  float WeightSum = 0.0;
#ifdef USE_PROBES
  if (uFlags.z > 0.5)
  {
    uint  Ds      = uint(max(uProbeGrid.z, 1.0));
    uint  Res     = uint(max(uProbeGrid.w, 1.0));
    uvec2 Probes  = uvec2(max(uProbeGrid.xy, vec2(0.0)));
    if (Probes.x > 0u && Probes.y > 0u)
    {
      vec2  Oct    = OctahedronEncode(ReflectDirection) * 0.5 + 0.5;
      ivec2 Center = ivec2(min(uvec2(Oct * float(Res)), uvec2(Res - 1u)));

      int   Last   = int(Res) - 1;
      int   Radius = int(clamp(4.0 * Roughness + 0.5, 0.0, 4.0));

      vec2  Coord  = (vec2(Pixel) + 0.5) / float(Ds) - 0.5;
      vec2  Base   = floor(Coord);
      vec2  Frac   = Coord - Base;
      for (int OffsetY = 0; OffsetY < 2; ++OffsetY)
      {
        for (int OffsetX = 0; OffsetX < 2; ++OffsetX)
        {
          int ProbeX = int(Base.x) + OffsetX;
          int ProbeY = int(Base.y) + OffsetY;
          if (ProbeX < 0 || ProbeY < 0 || ProbeX >= int(Probes.x) || ProbeY >= int(Probes.y))
          {
            continue;
          }
          float Weight = ((OffsetX != 0) ? Frac.x : (1.0 - Frac.x))
                       * ((OffsetY != 0) ? Frac.y : (1.0 - Frac.y));
          if (!(Weight > 0.0)) { continue; }
          vec3 Tap = vec3(0.0);
          float Taps = 0.0;
          for (int BlurY = -Radius; BlurY <= Radius; ++BlurY)
          {
            for (int BlurX = -Radius; BlurX <= Radius; ++BlurX)
            {
              ivec2 Texel = clamp(Center + ivec2(BlurX, BlurY), ivec2(0), ivec2(Last));
              Tap += texelFetch(uProbeRadiance,
                ivec2(int(uint(ProbeX) * Res + uint(Texel.x)), int(uint(ProbeY) * Res + uint(Texel.y))),
                0).rgb;
              Taps += 1.0;
            }
          }
          Accum += (Tap / max(Taps, 1.0)) * Weight;
          WeightSum += Weight;
        }
      }
    }
  }
#endif
  Accum     += ReflectionSkyRadiance(ReflectDirection) * 0.5;
  Accum     += ReflectionSkyIrradiance(Normal) * 0.5;
  WeightSum += 1.0;
  return Accum / max(WeightSum, 1.0e-6);
}
shared float SharedRoughness[64];
shared float SharedTileType;

vec4 ReflectionTrace(vec3 WorldPosition, vec3 Direction, float Roughness, out float OutDistance)
{
  OutDistance = 0.0;
  vec2  Extent      = max(uViewport.xy, vec2(1.0));
  int   Steps       = int(max(uCameraForward.w, 1.0));
  float StrideScale = max(uCameraUp.w, 1.01);
  float Thickness   = max(uCameraRight.w, 0.01);
  float MaxDistance = max(uCameraPosition.w, 0.1);

  float Travel = 0.05;
  float Stride = 0.05;
  bool  bPreviousInFront = false;
  for (int Step = 0; Step < Steps; ++Step)
  {
    if (!(Travel < MaxDistance)) { break; }
    vec3  Sample = WorldPosition + Direction * Travel;
    vec2  Uv;
    float RayDepth;
    if (!WorldToUv(Sample, Uv, RayDepth)) { break; }
    if (Uv.x < 0.0 || Uv.y < 0.0 || Uv.x >= 1.0 || Uv.y >= 1.0) { break; }
    ivec2 Pixel   = ivec2(min(Uv * Extent, Extent - vec2(1.0)));
    float Surface = DeviceZToLinearDepth(texelFetch(uSceneDepth, Pixel, 0).r);
    float Thick   = max(0.02, Stride * Thickness);
    bool  bBehind = (Surface > 0.0) && (RayDepth > Surface + Thick);
    if (bBehind && bPreviousInFront)
    {
      float StepFade = 1.0 - float(Step) / float(max(Steps, 1));
      OutDistance    = Travel;
      return vec4(texelFetch(uSceneColor, Pixel, 0).rgb,
        clamp(StepFade * ReflectionTraceWeight(Roughness), 0.0, 1.0));
    }
    bPreviousInFront = !bBehind;
    Travel += Stride;
    Stride *= StrideScale;
  }
  return vec4(0.0);
}

void main()
{
  uvec2 Pixel  = gl_WorkGroupID.xy * uvec2(8u) + gl_LocalInvocationID.xy;
  uint  Slot   = gl_LocalInvocationID.y * 8u + gl_LocalInvocationID.x;
  vec2  Extent = max(uViewport.xy, vec2(1.0));
  bool  bInside = (float(Pixel.x) < Extent.x && float(Pixel.y) < Extent.y);
  vec4  Material = bInside ? texelFetch(uNormalRoughness, ivec2(Pixel), 0)
                           : vec4(0.0, 1.0, 0.0, 1.0);

  SharedRoughness[Slot] = bInside && dot(Material.xyz,Material.xyz)>1e-10 ? Material.a : -1.0;
  barrier();

  if (Slot == 0u)
  {
    float Sum   = 0.0;
    float Count = 0.0;
    for (uint Index = 0u; Index < 64u; ++Index)
    {
      float Value = SharedRoughness[Index];
      if (Value >= 0.0) { Sum += Value; Count += 1.0; }
    }
    float Average = (Count > 0.0) ? (Sum / Count) : 0.0;
    float Type    = (Average <= uTiles.x) ? 0.0
                  : ((Average > uTiles.y) ? 2.0 : 1.0);
    SharedTileType    = Type;
    uint TileIndex = gl_WorkGroupID.y * ((uint(uViewport.x)+7u)/8u) + gl_WorkGroupID.x;

    uTileData[TileIndex] = uint(Type);
  }
  barrier();

  if (!bInside) { return; }

  vec3  N          = (dot(Material.xyz,Material.xyz)>1e-10 ? normalize(Material.xyz) : vec3(0,0,1));
  float Roughness  = Material.a;
  float Depth      = DeviceZToLinearDepth(texelFetch(uSceneDepth, ivec2(Pixel), 0).r);

  if (!(Depth > 0.0) || dot(Material.xyz,Material.xyz)<1e-10)
  {
    vec3 Sky = ReflectionSkyRadiance(PixelDirection(vec2(Pixel)));
    imageStore(uReflectionColor, ivec2(Pixel), vec4(Sky, 0.0));
    imageStore(uReflectionHit, ivec2(Pixel), vec4(0.0, 0.0, Roughness, SharedTileType));
    return;
  }
  vec3  World      = PixelWorld(vec2(Pixel), Depth);
  vec3  ViewDir    = PixelDirection(vec2(Pixel));
  vec2  Xi         = ReflectionHammersley(Pixel.x + Pixel.y * uint(max(uViewport.x, 1.0)),
                       uint(max(uCameraForward.w, 1.0)));
  vec3  ReflectDir = ReflectionGgxDirection(N, ViewDir, Roughness, uSunDirection.w, Xi);
  float TraceWeight = ReflectionTraceWeight(Roughness);

  vec3  Color       = ReflectionFallback(Pixel, N, ReflectDir, Roughness);
  float HitDistance = 0.0;
  float Confidence  = 0.0;

  if (Depth > 0.0 && SharedTileType < 1.5 && TraceWeight > 0.0)
  {
    float TracedDistance = 0.0;
    vec4  Traced = ReflectionTrace(World + N * 0.01, ReflectDir, Roughness, TracedDistance);
    if (Traced.a > 0.0)
    {
      float TracedWeight = TraceWeight * Traced.a;
      Color       = Traced.rgb * TracedWeight + Color * (1.0 - TracedWeight);
      Confidence  = TracedWeight;
      HitDistance = TracedDistance;
    }
  }
  imageStore(uReflectionColor, ivec2(Pixel), vec4(Color, TraceWeight));
  imageStore(uReflectionHit, ivec2(Pixel), vec4(HitDistance, Confidence, Roughness, SharedTileType));
}
)glsl";
inline constexpr char Temporal[] = R"glsl(float ReflectionLuminance(vec3 Color)
{
  return dot(Color, vec3(0.2126, 0.7152, 0.0722));
}

vec2 ReflectionDiscSample(uint Index, uint Count)
{
  float E1 = (float(Index) + 0.5) / float(max(Count, 1u));
  float E2 = fract(float(Index) * 0.61803398875 + 0.5);
  float R  = sqrt(E1);
  float A  = 6.28318530718 * E2;
  return vec2(R * cos(A), R * sin(A));
}

void main()
{
  uvec2 Pixel  = gl_WorkGroupID.xy * uvec2(8u) + gl_LocalInvocationID.xy;
  vec2  Extent = max(uViewport.xy, vec2(1.0));
  if (!(float(Pixel.x) < Extent.x && float(Pixel.y) < Extent.y)) { return; }

  ivec2 Coord      = ivec2(Pixel);
  vec4  Raw        = imageLoad(uReflectionColor, Coord);
  vec4  Hit        = imageLoad(uReflectionHit, Coord);
  vec4  Material   = texelFetch(uNormalRoughness, Coord, 0);
  float Roughness  = Hit.z;
  float Depth      = DeviceZToLinearDepth(texelFetch(uSceneDepth, Coord, 0).r);
  if (!(Depth>0.0) || dot(Material.xyz,Material.xyz)<1e-10) {
    imageStore(uReflectionFinal,Coord,vec4(Raw.rgb,1));
    return;
  }
  vec3  CenterN    = normalize(Material.xyz);

  vec3  Color     = Raw.rgb;
  if (uFlags.x > 0.5 && Roughness > 0.0)
  {
    float Radius = uFilter.x * clamp(Roughness * 8.0, 0.0, 1.0);
    if (Radius > 1.0)
    {
      vec3  World  = PixelWorld(vec2(Pixel), Depth);
      float Offset = dot(World, CenterN);
      float Lobe   = ReflectionLobeHalfAngle(Roughness) + 0.01;
      uint  Samples = uint(max(uFilter.y, 1.0));
      vec3  Accum  = Raw.rgb;
      float WeightSum = 1.0;
      for (uint Sample = 0u; Sample < Samples; ++Sample)
      {
        vec2  Disc     = ReflectionDiscSample(Sample, Samples) * Radius;
        vec2  Neighbor = floor(vec2(Pixel) + Disc);
        if (Neighbor.x < 0.0 || Neighbor.y < 0.0 || Neighbor.x >= Extent.x || Neighbor.y >= Extent.y)
        {
          continue;
        }
        ivec2 NCoord = ivec2(Neighbor);
        float NDepth = DeviceZToLinearDepth(texelFetch(uSceneDepth, NCoord, 0).r);
        if (!(NDepth > 0.0)) { continue; }
        vec3  NWorld = PixelWorld(Neighbor, NDepth);
        float Rel    = abs(dot(NWorld, CenterN) - Offset) / max(Depth, 1.0e-4);
        float DepthWeight = exp2(-max(uFilter.z, 0.0) * Rel * Rel);
        vec3  NeighborN = normalize(texelFetch(uNormalRoughness, NCoord, 0).xyz);
        float Angle = acos(clamp(dot(CenterN, NeighborN), -1.0, 1.0));
        float NormalWeight = 1.0 - clamp(Angle / Lobe, 0.0, 1.0);
        float Weight = DepthWeight * NormalWeight;
        if (!(Weight > 0.0)) { continue; }
        Accum += imageLoad(uReflectionColor, NCoord).rgb * Weight;
        WeightSum += Weight;
      }
      Color = Accum / max(WeightSum, 1.0e-6);
    }
  }

  float NextFrames = 1.0;
#ifdef HAS_HISTORY
  vec4 Clip=uPrevViewProj*vec4(PixelWorld(vec2(Pixel),Depth),1.0);
  vec2 PreviousUv=Clip.w>1e-6 ? Clip.xy/Clip.w*0.5+0.5 : vec2(-1);
  if (all(greaterThanEqual(PreviousUv,vec2(0))) && all(lessThan(PreviousUv,vec2(1)))) {
  vec4 History=imageLoad(uReflectionHistory,ivec2(min(PreviousUv*Extent,Extent-1.0)));
  float Frames  = History.a;
  if (uFlags.y > 0.5 && Frames > 0.5)
  {
    float MinLuma = 3.0e38;
    float MaxLuma = 0.0;
    for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
    {
      for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
      {
        ivec2 SampleCoord = Coord + ivec2(OffsetX, OffsetY);
        if (SampleCoord.x < 0 || SampleCoord.y < 0
          || SampleCoord.x >= int(Extent.x) || SampleCoord.y >= int(Extent.y))
        {
          continue;
        }
        float Luma = ReflectionLuminance(imageLoad(uReflectionColor, SampleCoord).rgb);
        MinLuma = min(MinLuma, Luma);
        MaxLuma = max(MaxLuma, Luma);
      }
    }
    vec3  Previous     = History.rgb;
    float PreviousLuma = ReflectionLuminance(Previous);
    if (PreviousLuma < MinLuma || PreviousLuma > MaxLuma) { Previous = Color; }
    float Ceiling = max(uParams.z, 1.0);
    float FramesNext = min(Frames + 1.0, Ceiling);
    float Alpha   = 1.0 / FramesNext;
    Color        = mix(Previous, Color, Alpha);
    NextFrames   = FramesNext;
  }
  }
#endif
  imageStore(uReflectionFinal, Coord, vec4(Color, NextFrames));
}
)glsl";
}
