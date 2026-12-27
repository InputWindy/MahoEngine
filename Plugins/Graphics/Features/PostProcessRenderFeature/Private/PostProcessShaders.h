// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/PassParameters.h>

#include <cstdint>
#include <string>
#include <type_traits>

namespace Maho::PostProcess
{
inline constexpr auto Vertex = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)glsl";

// Extract per sample before averaging. A single bright subpixel should survive
// the threshold. Extend the last texel at an odd edge, including a 1x1 view.
struct FExtract
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Scene, NearestClamp)
        MAHO_SHADER_VALUE(float, Threshold)
        MAHO_SHADER_VALUE(std::uint32_t, Premultiplied)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto VertexSource = Vertex;
    static constexpr auto FragmentSource = R"glsl(#version 460
#include <Maho/Parameters.glsl>
layout(location=0) out vec4 Color;
vec3 extractBright(ivec2 p, ivec2 high) {
    vec4 s = texelFetch(Scene, min(p, high), 0);
    float coverage = Params.Premultiplied != 0u ? s.a : 1.0;
    float peak = max(s.r, max(s.g, s.b));
    if (coverage <= 0.0 || peak <= 0.0) return vec3(0);
    float excess = max(0.0, peak - coverage * Params.Threshold);
    return max(s.rgb, vec3(0)) * (excess / peak);
}
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy) * 2;
    ivec2 high = textureSize(Scene, 0) - 1;
    vec3 sum = extractBright(p, high) + extractBright(p + ivec2(1,0), high)
             + extractBright(p + ivec2(0,1), high) + extractBright(p + ivec2(1,1), high);
    Color = vec4(sum * 0.25, 1);
}
)glsl";
};

// A separable nine-tap blur, pairing neighboring texels in linear filtering.
struct FBlur
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Bright, LinearClamp)
        MAHO_SHADER_VALUE(std::uint32_t, Vertical)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto VertexSource = Vertex;
    static constexpr auto FragmentSource = R"glsl(#version 460
#include <Maho/Parameters.glsl>
layout(location=0) out vec4 Color;
void main() {
    vec2 texel = 1.0 / vec2(textureSize(Bright, 0));
    vec2 uv = gl_FragCoord.xy * texel;
    vec2 stepUV = texel * (Params.Vertical != 0u ? vec2(0,1) : vec2(1,0));
    vec2 a = 1.38461538 * stepUV, b = 3.23076923 * stepUV;
    vec3 sum = textureLod(Bright, uv, 0).rgb * 0.22702703;
    sum += (textureLod(Bright, uv+a, 0).rgb + textureLod(Bright, uv-a, 0).rgb) * 0.31621622;
    sum += (textureLod(Bright, uv+b, 0).rgb + textureLod(Bright, uv-b, 0).rgb) * 0.07027027;
    Color = vec4(sum, 1);
}
)glsl";
};

MAHO_BEGIN_SHADER_PARAMETERS(FBloom)
    MAHO_SAMPLED_TEXTURE_2D(BloomImage, LinearClamp)
    MAHO_SHADER_VALUE(float, BloomStrength)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FNoBloom)
MAHO_END_SHADER_PARAMETERS()

// The variant without bloom binds just one texture and requires no filtering.
template<bool WithBloom>
struct TToneMap
{
    using FGlow = std::conditional_t<WithBloom, FBloom, FNoBloom>;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Scene, NearestClamp)
        MAHO_SHADER_VALUE(float, Exposure)
        MAHO_SHADER_VALUE(std::uint32_t, Curve)
        MAHO_SHADER_VALUE(std::uint32_t, Premultiplied)
        MAHO_INCLUDE_SHADER_PARAMETERS(FGlow, Glow)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto VertexSource = Vertex;
    static inline const auto FragmentSource = std::string("#version 460\n#include <Maho/Parameters.glsl>\n")
        + (WithBloom ? "#define MAHO_WITH_BLOOM\n" : "") + R"glsl(
layout(location=0) out vec4 Color;
vec3 mapToDisplay(vec3 x) {
    if (Params.Curve == 1u) return x / (1.0 + x);
    if (Params.Curve == 2u) {
        // Above 8 the fitted curve already saturates. Bound only its
        // polynomial evaluation after exposure to avoid an infinity ratio.
        x = min(x, vec3(8));
        x = (x * (2.51*x + 0.03)) / (x * (2.43*x + 0.59) + 0.14);
    }
    return clamp(x, 0.0, 1.0);
}
void main() {
    vec4 s = texelFetch(Scene, ivec2(gl_FragCoord.xy), 0);
    float coverage = Params.Premultiplied != 0u ? s.a : 1.0;
    vec3 rgb = coverage > 0.0 ? max(s.rgb, vec3(0)) / coverage : vec3(0);
#ifdef MAHO_WITH_BLOOM
    vec2 uv = gl_FragCoord.xy * 0.5 / vec2(textureSize(BloomImage, 0));
    rgb += Params.BloomStrength * textureLod(BloomImage, uv, 0).rgb;
#endif
    Color = vec4(mapToDisplay(rgb * Params.Exposure) * coverage, s.a);
}
)glsl";
};
} // namespace Maho::PostProcess
