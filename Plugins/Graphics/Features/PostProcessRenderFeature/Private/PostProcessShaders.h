// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "Raster.h"

#include <cstdint>
#include <string>
#include <type_traits>

namespace Maho::PostProcess
{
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
    // An HDR producer may overflow the FP16 attachment. Keep bright ratios finite.
    s.rgb = min(s.rgb, vec3(65504));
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

// Thin-lens circle of confusion in screen pixels. The sign distinguishes
// near and far defocus. Reject a nearer surface unless its disk covers the
// destination, and keep in-focus silhouettes from leaking onto the sky.
struct FLensGather
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Scene, LinearClamp)
        MAHO_SAMPLED_TEXTURE_2D(Depth, NearestClamp)
        MAHO_SHADER_VALUE(float, Bias)
        MAHO_SHADER_VALUE(float, Scale)
        MAHO_SHADER_VALUE(float, FilterRadius)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto VertexSource = Vertex;
    static constexpr auto FragmentSource = R"glsl(#version 460
#include <Maho/Parameters.glsl>
layout(location=0) out vec4 Color;
float coc(float d) { return clamp(Params.Bias-Params.Scale*d,-12.0,12.0); }
void main() {
    ivec2 p=ivec2(gl_FragCoord.xy);
    vec2 inverseSize=1.0/vec2(textureSize(Scene,0));
    float center=coc(texelFetch(Depth,p,0).r);
    float radius=length(vec2(center,Params.FilterRadius));
    Color=texelFetch(Scene,p,0);
    if (radius<0.45) return;
    vec4 sum=Color;
    float total=1.0;
    vec2 dir=vec2(1.0,0.0);
    for (int i=0; i<20; ++i) {
        float r=radius*sqrt((float(i)+0.5)/20.0);
        vec2 uv=(gl_FragCoord.xy+dir*r)*inverseSize;
        float sampleRadius=coc(textureLod(Depth,uv,0).r);
        // Signed radii increase monotonically with distance. A nearer
        // sample can only obscure the pixel within its own blur disc.
        // A more distant surface may show through a blurred silhouette
        // within the receiver disc. Limit the contribution from a much
        // wider foreground disc by the ratio of the sampled areas.
        float source=length(vec2(sampleRadius,Params.FilterRadius));
        bool nearer=sampleRadius<center;
        float extent=nearer ? source : radius;
        float w=smoothstep(r-0.75,r+0.5,extent);
        if (nearer) w*=min(1.,radius*radius/max(source*source,1.e-6));
        sum+=textureLod(Scene,uv,0)*w;
        total+=w;
        dir=mat2(-0.73736888,0.67549029,-0.67549029,-0.73736888)*dir;
    }
    Color=mix(Color,sum/total,smoothstep(0.45,1.0,radius));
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
MAHO_BEGIN_SHADER_PARAMETERS(FLattice)
    MAHO_SAMPLED_TEXTURE_2D(DisplayLattice, LinearClamp)
MAHO_END_SHADER_PARAMETERS()

template<bool WithBloom, bool WithLattice = false>
struct TToneMap
{
    using FTransform = std::conditional_t<WithLattice, FLattice, FNoBloom>;
    using FGlow = std::conditional_t<WithBloom, FBloom, FNoBloom>;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Scene, NearestClamp)
        MAHO_SHADER_VALUE(float, Exposure)
        MAHO_SHADER_VALUE(std::uint32_t, Curve)
        MAHO_SHADER_VALUE(std::uint32_t, Premultiplied)
        MAHO_INCLUDE_SHADER_PARAMETERS(FGlow, Glow)
        MAHO_INCLUDE_SHADER_PARAMETERS(FTransform, Transform)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto VertexSource = Vertex;
    static inline const auto FragmentSource = std::string("#version 460\n#include <Maho/Parameters.glsl>\n")
        + (WithBloom ? "#define MAHO_WITH_BLOOM\n" : "")
        + (WithLattice ? "#define MAHO_WITH_LATTICE\n" : "") + R"glsl(
layout(location=0) out vec4 Color;
vec3 mapToDisplay(vec3 x) {
#ifdef MAHO_WITH_LATTICE
    vec2 size=vec2(textureSize(DisplayLattice,0));
    vec3 p=clamp(log2(vec3(1)+256.0*x)/16.0,0.0,1.0)*(size.y-1.0);
    float lo=min(floor(p.z),size.y-2.0);
    vec2 a=vec2(p.x+lo*size.y,p.y)+0.5;
    vec3 lower=textureLod(DisplayLattice,a/size,0).rgb;
    vec3 upper=textureLod(DisplayLattice,(a+vec2(size.y,0))/size,0).rgb;
    return clamp(mix(lower,upper,p.z-lo),0.0,1.0);
#else
    if (Params.Curve == 1u) return x / (1.0 + x);
    if (Params.Curve == 2u) {
        // Above 8 the fitted curve already saturates. Bound only its
        // polynomial evaluation after exposure to avoid an infinity ratio.
        x = min(x, vec3(8));
        x = (x * (2.51*x + 0.03)) / (x * (2.43*x + 0.59) + 0.14);
    }
    return clamp(x, 0.0, 1.0);
#endif
}
void main() {
    vec4 s = texelFetch(Scene, ivec2(gl_FragCoord.xy), 0);
    float coverage = Params.Premultiplied != 0u ? s.a : 1.0;
    vec3 rgb = coverage > 0.0 ? clamp(s.rgb, 0.0, 65504.0) / coverage : vec3(0);
#ifdef MAHO_WITH_BLOOM
    vec2 uv = gl_FragCoord.xy * 0.5 / vec2(textureSize(BloomImage, 0));
    rgb += Params.BloomStrength * textureLod(BloomImage, uv, 0).rgb;
#endif
    Color = vec4(mapToDisplay(rgb * Params.Exposure) * coverage, s.a);
}
)glsl";
};
} // namespace Maho::PostProcess
