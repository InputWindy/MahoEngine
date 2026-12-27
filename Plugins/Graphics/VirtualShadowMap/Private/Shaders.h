// Adapted from Maho2 VirtualShadowMap (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <VirtualShadowMap/VirtualShadowMap.h>
#include <VirtualShadowMap/Clipmap.h>

namespace Maho::VirtualShadow::Detail
{
struct FReset
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_WRITE_BUFFER(Table)
        MAHO_SHADER_VALUE(std::uint32_t, Count)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    for (; i < Params.Count; i += gl_NumWorkGroups.x*64u) Table[i] = 0u;
}
)glsl";
};

template<bool Bits>
struct TMarkDepth
{
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FFloat)
        MAHO_SAMPLED_TEXTURE_2D(Depth, NearestClamp)
    MAHO_END_SHADER_PARAMETERS()
    MAHO_BEGIN_SHADER_PARAMETERS(FUInt)
        MAHO_SAMPLED_UINT_TEXTURE_2D(Depth, NearestClamp)
    MAHO_END_SHADER_PARAMETERS()
    using FSource = std::conditional_t<Bits,FUInt,FFloat>;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FSource, SourceDepth)
        MAHO_READ_BUFFER(ProjectionData)
        MAHO_READ_WRITE_BUFFER(Feedback)
        MAHO_SHADER_VALUE(FShaderMatrix4, ClipToWorld)
        MAHO_SHADER_VALUE(std::uint32_t, Count)
        MAHO_SHADER_VALUE(std::uint32_t, SunLevels)
        MAHO_SHADER_VALUE(std::uint32_t, Dilation)
        MAHO_SHADER_VALUE(float, PixelScale)
    MAHO_END_SHADER_PARAMETERS()
    static inline const std::string Source = std::string(R"glsl(#version 460
#include <Maho/Parameters.glsl>
)glsl") + ClipmapSource + R"glsl(
float sceneDepth(ivec2 pixel) {
)glsl" + (Bits ? "return uintBitsToFloat(texelFetch(Depth,pixel,0).x);" : "return texelFetch(Depth,pixel,0).x;")
        + R"glsl(
}
vec4 readVector(uint i) {
    return uintBitsToFloat(uvec4(ProjectionData[i],ProjectionData[i+1u],ProjectionData[i+2u],ProjectionData[i+3u]));
}
void main() {
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 extent = textureSize(Depth,0);
    if (any(greaterThanEqual(pixel,extent))) return;
    float depth = sceneDepth(pixel);
    if (!(depth > 0.0 && depth <= 1.0)) return;
    vec2 ndc = (vec2(pixel)+0.5)*(2.0/vec2(extent))-1.0;
    vec4 h = Params.ClipToWorld * vec4(ndc,depth,1);
    if (!(h.w > 1.e-9)) return;
    vec3 p = h.xyz/h.w;
    if (any(isnan(p)) || any(isinf(p))) return;
    for (uint i=0u; i<Params.Count; ++i) {
        uint base = i*44u;
        vec4 light = readVector(base+40u);
        vec4 parameters = readVector(base+36u);
        float distanceToLight = length(p-light.xyz);
        float bias = parameters.x+parameters.y;
        bool sun = i < Params.SunLevels;
        bool mask = (ProjectionData[base+35u] & 1u) != 0u;
        if (sun) {
            float level = VsmClipmapLod(distanceToLight,light.w,parameters);
            if (uint(clamp(level,0.0,float(Params.SunLevels-1u))) != i) continue;
        } else if (distanceToLight > light.w) continue;
        mat4 proj = mat4(readVector(base),readVector(base+4u),readVector(base+8u),readVector(base+12u));
        vec4 q = proj * vec4(p,1);
        if (!(q.w > 0.0 && all(greaterThanEqual(q.xyz,vec3(0))) && all(lessThanEqual(q.xyz,vec3(q.w))))) continue;
        uint levelDim = 128u, first = i*21845u;
        if (!sun && mask) {
            float scale = uintBitsToFloat(ProjectionData[base+16u]);
            float footprint = max(distanceToLight*Params.PixelScale,1.e-4)*scale/q.w*16384.0;
            uint mip = uint(clamp(log2(max(1.0,footprint)) + bias,0.0,7.0));
            for (uint m=0u; m<mip; ++m) { first += levelDim*levelDim; levelDim >>= 1u; }
        }
        uint spanPixels = 128u*levelDim;
        uvec2 t = min(uvec2(spanPixels-1u),uvec2(q.xy/q.w*float(spanPixels)));
        uvec2 page = t>>7u;
        uint offset = 5u*(first + page.y*levelDim + page.x);
        atomicOr(Feedback[offset],9u);
        if (mask) {
            uvec2 quad = (t>>6u)&1u;
            uvec2 cell = (t>>4u)&3u;
            atomicOr(Feedback[offset+1u+2u*quad.y+quad.x],1u<<(4u*cell.y+cell.x));
        }
        if (Params.Dilation != 0u) {
            ivec2 low = max(ivec2(page)-1,ivec2(0));
            ivec2 high = min(ivec2(page)+1,ivec2(levelDim-1u));
            for (int y=low.y; y<=high.y; ++y)
                for (int x=low.x; x<=high.x; ++x)
                    if (x!=int(page.x) || y!=int(page.y))
                        atomicOr(Feedback[5u*(first+uint(y)*levelDim+uint(x))],9u);
        }
    }
}
)glsl";
};

struct FMarkPages
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Pages)
        MAHO_READ_WRITE_BUFFER(Table)
        MAHO_SHADER_VALUE(std::uint32_t, Count)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= Params.Count) return;
    uint address = Pages[8u*i];
    Table[address] = Pages[8u*i+1u];
}
)glsl";
};

// R32_UINT is a colour attachment containing reverse-Z bits. The depth
// attachment selects the nearest fragment without fragment image atomics.
// Each draw starts with a far-plane triangle to clear this page alone.
struct FRaster
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Matrices)
        MAHO_READ_BUFFER(Positions)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto VertexSource = R"glsl(#version 460
#include <Maho/Parameters.glsl>
vec4 columnAt(uint i) {
    return uintBitsToFloat(uvec4(Matrices[i],Matrices[i+1u],Matrices[i+2u],Matrices[i+3u]));
}
void main() {
    uint j = uint(gl_VertexIndex);
    if (j < 3u) {
        vec2 uv = vec2((j << 1u) & 2u, j & 2u);
        gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
        return;
    }
    uint i = (j-3u)*3u;
    uint b = uint(gl_InstanceIndex)*16u;
    vec3 pos = uintBitsToFloat(uvec3(Positions[i],Positions[i+1u],Positions[i+2u]));
    mat4 m = mat4(columnAt(b),columnAt(b+4u),columnAt(b+8u),columnAt(b+12u));
    gl_Position = m * vec4(pos,1.0);
}
)glsl";
    static constexpr auto FragmentSource = R"glsl(#version 460
#include <Maho/Parameters.glsl>
layout(location=0) out uint DepthBits;
void main() {
    DepthBits = floatBitsToUint(gl_FragCoord.z);
}
)glsl";
};
} // namespace Maho::VirtualShadow::Detail
