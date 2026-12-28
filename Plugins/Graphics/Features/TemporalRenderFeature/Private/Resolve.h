// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/PassParameters.h>

#include <string>
#include <type_traits>

namespace Maho::Temporal::Detail
{
MAHO_BEGIN_SHADER_PARAMETERS(FSeed)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FReproject)
    MAHO_SAMPLED_TEXTURE_2D(OldColor, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(OldDepth, NearestClamp)
    MAHO_SHADER_VALUE(FShaderMatrix4, ClipToPrevious)
    MAHO_SHADER_VALUE(FShaderFloat4, Blend)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FMotion)
    MAHO_SAMPLED_TEXTURE_2D(Velocity, NearestClamp)
MAHO_END_SHADER_PARAMETERS()

// First use and cuts never bind uninitialized images. The static variant
// needs no dummy velocity texture or synthetic zero-motion pass.
template<bool History, bool Motion>
struct TResolve
{
    using FOld = std::conditional_t<History, FReproject, FSeed>;
    using FVelocity = std::conditional_t<Motion, FMotion, FSeed>;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Scene, LinearClamp)
        MAHO_SAMPLED_TEXTURE_2D(Depth, NearestClamp)
        MAHO_SHADER_VALUE(FShaderFloat4, Screen)
        MAHO_INCLUDE_SHADER_PARAMETERS(FOld, Old)
        MAHO_INCLUDE_SHADER_PARAMETERS(FVelocity, MotionData)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto VertexSource = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)glsl";

    static inline const auto FragmentSource = std::string("#version 460\n#include <Maho/Parameters.glsl>\n")
        + (History ? "#define TEMPORAL_HISTORY\n" : "") + (Motion ? "#define TEMPORAL_VELOCITY\n" : "")
        + R"glsl(
layout(location=0) out vec4 Color;
layout(location=1) out float DeviceDepth;

#ifdef TEMPORAL_HISTORY
// Keep the subpixel offset from the chosen depth sample to the output
// location. Reprojecting the texel center directly would add jitter to the
// motion of every static surface whenever the render grid changes.
bool reproject(ivec2 pixel, vec2 grid, vec2 uv, out vec2 previousUV, out float previousZ) {
#ifdef TEMPORAL_VELOCITY
    vec4 velocity = texelFetch(Velocity, pixel, 0);
    if (any(isnan(velocity)) || any(isinf(velocity)) || velocity.w < 0.0) return false;
    if (velocity.w > 0.0) {
        previousUV = uv + velocity.xy;
        previousZ = velocity.z;
        return true;
    }
#endif
    vec2 center = (vec2(pixel) + 0.5) / grid - Params.Screen.zw;
    vec4 clip = Params.ClipToPrevious * vec4(center * 2.0 - 1.0, DeviceDepth, 1.0);
    if (!(clip.w > 0.0) || any(isinf(clip)) || any(isnan(clip))) return false;
    previousUV = uv + (clip.xy / clip.w * 0.5 + 0.5 - center);
    previousZ = clip.z / clip.w;
    return true;
}

// Depth-test each bilinear tap before sampling its color. The sum of
// surviving weights also controls confidence at disocclusion boundaries.
vec4 gatherHistory(vec2 uv, float expected) {
    ivec2 size = textureSize(OldDepth, 0);
    vec2 pos = uv * vec2(size) - 0.5;
    ivec2 base = ivec2(floor(pos));
    vec2 f = fract(pos);
    vec4 sum = vec4(0.0);
    for (int y = 0; y <= 1; ++y) {
        for (int x = 0; x <= 1; ++x) {
            ivec2 p = clamp(base + ivec2(x,y), ivec2(0), size - 1);
            float w = (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
            if (w == 0.0) continue;
            float z = texelFetch(OldDepth, p, 0).r;
            if (!(z >= 0.0 && z <= 1.0 && abs(z - expected) <= Params.Blend.y)) continue;
            vec4 old = texelFetch(OldColor, p, 0);
            if (any(isnan(old)) || any(isinf(old))) continue;
            if (Params.Blend.w > 0.0) {
                if (old.a <= 0.0) continue;
                old.rgb *= Color.a / old.a;
            }
            sum += vec4(old.rgb, 1.0) * w;
        }
    }
    return sum;
}
#endif

void main() {
    vec2 uv = gl_FragCoord.xy * Params.Screen.xy;
    vec2 source = uv + Params.Screen.zw;
    ivec2 size = textureSize(Scene, 0);
    ivec2 pixel = clamp(ivec2(floor(source * vec2(size))), ivec2(0), size - 1);
    vec4 current = textureLod(Scene, source, 0);
    // A transient overflow must not turn a persistent page into NaNs.
    Color = clamp(mix(current, vec4(0.0), isnan(current)), -65504.0, 65504.0);
    DeviceDepth = texelFetch(Depth, pixel, 0).r;
#ifdef TEMPORAL_HISTORY
    if (!(DeviceDepth >= 0.0 && DeviceDepth <= 1.0)) return;
    vec2 oldUV;
    float expected;
    if (!reproject(pixel, vec2(size), uv, oldUV, expected)) return;
    if (!(expected >= 0.0 && expected <= 1.0)
        || !all(greaterThanEqual(oldUV, vec2(0.0))) || !all(lessThan(oldUV, vec2(1.0)))) return;
    vec4 old = gatherHistory(oldUV, expected);
    if (old.w <= 0.0) return;

    // Clamp history to the current local color envelope before combining.
    // Alpha always comes from this frame, including fractional coverage.
    vec3 lo = Color.rgb, hi = Color.rgb;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            ivec2 p = clamp(pixel + ivec2(x,y), ivec2(0), size - 1);
            vec3 neighbor = texelFetch(Scene, p, 0).rgb;
            lo = min(lo, neighbor);
            hi = max(hi, neighbor);
        }
    }
    float motion = length((oldUV - uv) / Params.Screen.xy);
    float weight = Params.Blend.x * old.w / (1.0 + Params.Blend.z * motion);
    Color.rgb = mix(Color.rgb, clamp(old.rgb / old.w, lo, hi), clamp(weight, 0.0, 1.0));
#endif
}
)glsl";
};
} // namespace Maho::Temporal::Detail
