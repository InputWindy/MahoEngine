// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <string_view>

namespace Maho::GPUDriven
{
// Both vertex-factory and visibility paths must publish the same surface.
// A positive RGB shared exponent leaves three bits for the model. The other
// word carries the toon shadow colour and occlusion. No sampler per model.
inline constexpr std::string_view SurfaceEncoding = R"glsl(
#ifndef MAHO_GPU_TRANSLUCENT
layout(location=2) out uvec2 EncodedSurface;
#endif
uvec2 packSurface(vec4 emissionModel, vec3 tint, float ao) {
    vec3 e = clamp(emissionModel.xyz, vec3(0.0), vec3(65504.0));
    float peak = max(max(e.x, e.y), max(e.z, 0.000030517578125));
    float power = ceil(log2(peak));
    uint rgb = packUnorm4x8(vec4(e * exp2(-power), 0.0));
    return uvec2(rgb | (uint(power+15.0) << 24u) | (uint(emissionModel.w) << 29u),
                 packUnorm4x8(vec4(tint,ao)));
}

// Lightweight directional-only mode, including forward-translucent draws.
// Deferred shading uses reconstructed world position, camera and light lists.
vec3 forwardSurface(vec3 base, vec3 n, vec4 e, vec3 tint, vec3 sun, float strength, float ao) {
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
