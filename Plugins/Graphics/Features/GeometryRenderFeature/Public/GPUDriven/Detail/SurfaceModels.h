// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <Material/SurfaceProgram.h>
#include <Material/MaterialTemplates.h>
#include <string>
#include <string_view>

namespace Maho::GPUDriven
{
// MotionView[8] follows the two stable projections. A shared instance
// may regain main-view eligibility while remaining visible to a capture.
inline constexpr std::string_view MotionEligibility = R"glsl(
bool hasSurfaceHistory(uvec2 excluded) {
    return (MotionView[8].x & excluded.y) == 0u && (MotionView[8].y & ~excluded.x) != 0u;
}
)glsl";

// Both paths interpolate world positions first. Perspective division
// happens at the covered pixel. A missing/behind-camera history is rejected.
inline constexpr std::string_view MotionSource = R"glsl(
layout(location=3) out vec4 SceneMotion;
mat4 motionMatrix(uint i) {
    return mat4(uintBitsToFloat(MotionView[i]), uintBitsToFloat(MotionView[i+1u]),
                uintBitsToFloat(MotionView[i+2u]), uintBitsToFloat(MotionView[i+3u]));
}
vec4 surfaceMotion(vec3 world, vec3 previous) {
    vec4 c = motionMatrix(0u) * vec4(world, 1);
    vec4 p = motionMatrix(4u) * vec4(previous, 1);
    if (!(c.w > 0.0 && p.w > 0.0 && p.z >= 0.0 && p.z <= p.w)) return vec4(0,0,0,-1);
    vec2 delta = 0.5 * (p.xy / p.w - c.xy / c.w);
    if (!all(lessThanEqual(abs(delta),vec2(1)))) return vec4(0,0,0,-1);
    return vec4(delta, p.z / p.w, 1.0);
}
)glsl";

inline constexpr std::string_view SurfaceSampler = R"glsl(
vec4 SurfaceTexture(uint ref, vec2 uv, vec2 dx, vec2 dy) {
    return textureGrad(uMahoBindlessTextures[nonuniformEXT(ref & SurfaceSlotMask)], uv, dx, dy);
}
vec4 SurfaceBase(uint row, vec2 uv, vec2 dx, vec2 dy) {
    if (PARAM_FOR_Textured(row)) return SurfaceTexture(PARAM_FOR_Albedo(row), uv, dx, dy);
    return vec4(1.0);
}
)glsl";
inline constexpr std::string_view SurfaceSignature = R"glsl(
void Surface(in FMaterialPixelParams mp, vec4 WorldTangent, vec2 dx, vec2 dy,
             inout FMaterialSurfaceOut surf, out float ao) {
)glsl";

// Both paths supply interpolated attributes, raw UV0 gradients and pixel centres.
// Derivatives must be supplied by the caller since resolve can run in a vertex stage.
inline constexpr std::string_view SurfacePixelEvaluation = R"glsl(
FMaterialSurfaceOut mahoEvaluatePixel(uint materialRow, vec3 world, vec3 normal, vec4 tangent,
    vec2 uv, vec2 dx, vec2 dy, vec2 pixel, vec2 extent, out float ao) {
    FMaterialPixelParams mp = FMaterialPixelParams(world, normal, uv, materialRow, Params.MaterialTimes.x,
        tangent, Params.MaterialEye.xyz, pixel / extent);
    FMaterialSurfaceOut surf = MahoDefaultSurface();
    Surface(mp, tangent, dx, dy, surf, ao);
    return surf;
}
)glsl";

inline void AppendSurfaceBase(std::string& Out)
{
    Out += "\nconst uint SurfaceSlotMask = " + std::to_string(FMaterialTextureRef::KSlotMask) + "u;\n";
    Out += MaterialCoverage;
    Out += SurfaceSampler;
}

inline void AppendSilhouette(const FMaterialEmitContext& Ctx, std::string& Out)
{
    const auto Snippet = Ctx.FindWrappedCodeBlock("Silhouette");
    if (Snippet.empty())
        Out += "\n#define surfacePosition(r,p,uv,t) (p)\n#define surfaceOpacity(r,a,uv,t) (a)\n";
    else Out += Snippet;
}

inline void AppendSurfaceProgram(const FMaterialEmitContext& Ctx, std::string& Out)
{
    AppendSurfaceBase(Out);
    Out += MaterialSurfaceMaps;
    if (const auto Body=Ctx.FindWrappedCodeBlock("SurfaceBody"); !Body.empty())
        AppendMaterialVariant(Out,"evaluateProgram",Body);
    Out += SurfaceSignature;
    if (!Ctx.FindWrappedCodeBlock("SurfaceShading").empty())
        Out += "    beginSurface(uint(PARAM_FOR_EmissionModel(mp.InstanceId).w));\n";
    Out += Ctx.FindWrappedCodeBlock("Surface");
    Out += Ctx.FindWrappedCodeBlock("Dispatch");
    Out += "}\n";
    Out += SurfacePixelEvaluation;
}

inline void HashSurfaceProgram(FMaterialHasher& H) noexcept
{
    H.AppendText("GPUDriven.Surface.3");
    H.AppendText(MotionEligibility);
    H.AppendText(MotionSource);
    H.AppendText(MaterialSurfaceABI);
    H.AppendText(MaterialSurfaceMaps);
    H.AppendText(MaterialSurfaceSignature);
    H.AppendText(MaterialFinishSurface);
    H.AppendText(MaterialCoverage);
    H.AppendText(SurfaceSampler);
    H.AppendText(SurfaceSignature);
    H.AppendText(SurfacePixelEvaluation);
    H.AppendU32(FMaterialTextureRef::KSlotMask);
}

// Both vertex-factory and visibility paths must publish the same surface.
// A positive RGB shared exponent leaves three bits for the model. The other
// word carries the toon shadow colour and occlusion. No sampler per model.
inline constexpr std::string_view SurfaceEncoding = R"glsl(
#ifndef MAHO_GPU_TRANSLUCENT
layout(location=2) out uvec2 EncodedSurface;
#ifdef MAHO_PAYLOAD_COUNT
#ifdef MAHO_VELOCITY
layout(location=4) out vec4 ModelAttributes[MAHO_PAYLOAD_COUNT];
#else
layout(location=3) out vec4 ModelAttributes[MAHO_PAYLOAD_COUNT];
#endif
#endif
#endif
// Deferred lighting already clamps roughness to [0.04,1]. Reserve the
// sign of this floating-point channel for receivers excluded from shadows.
// Never encode negative zero, including for a mirror with roughness zero.
float encodeRoughness(float value, uint drawRow) {
    return (drawRow & 0x80000000u) == 0u ? max(value,0.0) : -max(value,0.04);
}
uvec2 packSurface(vec4 emissionModel, vec3 tint, float ao) {
    vec3 e = clamp(emissionModel.xyz, vec3(0.0), vec3(65504.0));
    float peak = max(max(e.x, e.y), max(e.z, 0.000030517578125));
    float power = ceil(log2(peak));
    uint rgb = packUnorm4x8(vec4(e * exp2(-power), 0.0));
    uint model = uint(emissionModel.w);
    uint other = packUnorm4x8(vec4(tint,ao));
#ifdef MAHO_PROJECT_MODELS
    // Only the built-in toon model needs its shadow tint. For project
    // models these 24 bits store the full model index, preserving AO.
    if (model >= 8u) { other = (other & 0xff000000u) | model; model = 7u; }
#if defined(MAHO_PAYLOAD_COUNT) && !defined(MAHO_GPU_TRANSLUCENT)
    for (int i=0; i<MAHO_PAYLOAD_COUNT; ++i)
        ModelAttributes[i] = clamp(MahoPayload[i],vec4(-65504.),vec4(65504.));
#endif
#endif
    return uvec2(rgb | (uint(power+15.0) << 24u) | (model << 29u), other);
}

vec4 surfaceEmission(FMaterialSurfaceOut surf, uint row) {
#ifdef MAHO_PROJECT_MODELS
    return vec4(surf.Emissive, float(MahoSurfaceModel));
#else
    return vec4(surf.Emissive, PARAM_FOR_EmissionModel(row).w);
#endif
}

// Lightweight directional-only mode, including forward-translucent draws.
// Deferred shading uses reconstructed world position, camera and light lists.
vec3 forwardSurface(FMaterialSurfaceOut surf, vec3 world, vec4 e, vec3 tint, vec3 sun, float strength, float ao) {
    vec3 base = surf.BaseColor, n = surf.Normal;
#ifdef MAHO_PROJECT_MODELS
    if (e.w >= 8.) {
        // Direction towards increasing clip depth for perspective and
        // orthographic reverse-Z views. This path has no lighting UBO.
        vec4 dz = inverse(Params.ViewProjection)[2];
        vec3 v = dz.xyz-world*dz.w;
        v = dot(v,v)>1e-12 ? normalize(v) : n;
        float clipW = (Params.ViewProjection*vec4(world,1.)).w;
        SurfacePoint s = SurfacePoint(world,n,v,base,surf.Roughness,surf.Metallic,clipW,uint(e.w),e.rgb,vec3(0.),ao);
        vec3 indirect = ProjectIndirect(s,vec3(ao),vec3(0.));
        vec3 direct = strength>0. ? ProjectDirect(s,sun,vec3(1.)) : vec3(0.);
        return mix(indirect,direct,strength) + e.rgb;
    }
#endif
    if (e.w == 3.0) return base + e.rgb;
    float cosine = dot(n, sun);
    vec3 direct = base * max(cosine, 0.0);
    if (e.w == 1.0) direct = base * mix(tint, vec3(1.0), smoothstep(.35,.45,cosine));
    if (e.w == 2.0) direct = base * clamp((cosine+.45)/1.45,0.,1.);
    if (e.w == 4.0) direct = base * vec3(.06,.22,.26) + vec3(.02 * max(cosine,0.));
    return mix(base * ao, direct, strength) + e.rgb;
}
)glsl";
} // namespace Maho::GPUDriven
