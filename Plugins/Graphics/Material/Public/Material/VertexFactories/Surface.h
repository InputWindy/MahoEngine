// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/VertexFactories/Standard.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace Maho
{
// Origin is corner (0,0). AxisU and AxisV span the unit quad, including
// scale and rotation. Supply finite, independent axes in relative world XY.
struct FSpriteVertexTransform
{
    FShaderFloat2 Origin{};
    FShaderFloat2 AxisU{1, 0};
    FShaderFloat2 AxisV{0, 1};
    float Depth = 0;
};

struct FSpriteVertexData
{
    FSpriteVertexTransform Current{};
    std::uint32_t MaterialIndex = 0;
    FSpriteVertexTransform Previous{};
    std::uint32_t Padding = 0;
    FShaderFloat4 UVRect{0, 0, 1, 1}; // (u0,v0,u1,v1), including atlas flips
    FShaderFloat4 Color{1, 1, 1, 1};
};
static_assert(sizeof(FSpriteVertexTransform) == 28 && offsetof(FSpriteVertexTransform, Depth) == 24);
static_assert(std::is_trivially_copyable_v<FSpriteVertexData> && sizeof(FSpriteVertexData) == 96
    && offsetof(FSpriteVertexData, MaterialIndex) == 28 && offsetof(FSpriteVertexData, Previous) == 32
    && offsetof(FSpriteVertexData, UVRect) == 64 && offsetof(FSpriteVertexData, Color) == 80);

MAHO_BEGIN_SHADER_PARAMETERS(FSpriteVertexParameters)
    MAHO_READ_BUFFER(VFSprites)
MAHO_END_SHADER_PARAMETERS()

// Draw(6, count, 0, first) with a triangle list. instanceId includes first.
// VFSprites holds one FSpriteVertexData per absolute ID. Check the range
// against the uploaded records and the shader's 32-bit word offsets.
struct FSpriteVertexFactory final : TStandardVertexFactory<FSpriteVertexFactory, FSpriteVertexParameters>
{
    static constexpr std::string_view Name = "Sprite";
    static constexpr std::string_view Source = R"glsl(
vec4 VFSpriteVector(uint i) {
    return uintBitsToFloat(uvec4(VFSprites[i], VFSprites[i+1u], VFSprites[i+2u], VFSprites[i+3u]));
}
vec3 VFSpritePosition(vec4 originU, vec3 vDepth, vec2 corner) {
    return vec3(originU.xy + corner.x * originU.zw + corner.y * vDepth.xy, vDepth.z);
}
vec2 VFSpriteCorner(uint vertexId) {
    const vec2 corners[6] = vec2[](vec2(0,0), vec2(1,0), vec2(1,1),
                                   vec2(0,0), vec2(1,1), vec2(0,1));
    return corners[vertexId];
}
vec2 VFReadUV(uint vertex, uint channel, vec2 uv0) {
    return channel == 0u ? uv0 : channel == 1u ? VFSpriteCorner(vertex) : vec2(0);
}
vec4 VFReadColor(uint vertex, uint channel) {
    return channel == 0u ? VFSpriteVector(uint(gl_InstanceIndex) * 24u + 20u) : vec4(1);
}
vec4 VFReadData(uint vertex, uint channel) { return vec4(0); }
FVertexFactoryOutput GetVertexFactoryOutput(uint vertexId, uint instanceId) {
    vec2 corner = VFSpriteCorner(vertexId);
    uint i = instanceId * 24u;
    vec4 originU = VFSpriteVector(i);
    vec3 vDepth = VFSpriteVector(i + 4u).xyz;
    vec4 rect = VFSpriteVector(i + 16u);
    float uSign = rect.z < rect.x ? -1.0 : 1.0;
    float vSign = rect.w < rect.y ? -1.0 : 1.0;
    float orientation = sign(determinant(mat2(originU.zw, vDepth.xy)));
    vec4 tangent = vec4(uSign * normalize(originU.zw), 0.0, uSign * vSign * orientation);
    return FVertexFactoryOutput(
        VFSpritePosition(originU, vDepth, corner),
        VFSpritePosition(VFSpriteVector(i + 8u), VFSpriteVector(i + 12u).xyz, corner),
        vec3(0,0,1), tangent, mix(rect.xy, rect.zw, corner), VFSprites[i + 7u]);
}
)glsl";
};

// Local XY grid with height on +Z. Object rotates it into the chosen world
// convention. The heightmap's red channel holds one sample per grid point
// at mip 0. Offsets are texels of the first point, not counts of quads.
struct FLandscapeVertexData
{
    FVertexObjectData Object{};
    std::uint32_t QuadsX = 1;
    std::uint32_t QuadsY = 1;
    std::uint32_t OffsetX = 0;
    std::uint32_t OffsetY = 0;
    FShaderFloat2 Spacing{1, 1};
    float HeightScale = 1;
    float HeightBias = 0;

    // Check before uploading. The full grid must fit the atlas and the
    // largest row-major grid point ID must fit in a uint32.
    [[nodiscard]] bool Fits(std::uint32_t Width, std::uint32_t Height) const noexcept
    {
        return Width <= INT32_MAX && Height <= INT32_MAX && QuadsX && QuadsY
            && OffsetX < Width && QuadsX < Width - OffsetX
            && OffsetY < Height && QuadsY < Height - OffsetY
            && (std::uint64_t{QuadsX} + 1) * (std::uint64_t{QuadsY} + 1) <= std::uint64_t{UINT32_MAX} + 1
            && std::isfinite(Spacing[0]) && Spacing[0] > 0 && std::isfinite(Spacing[1]) && Spacing[1] > 0
            && std::isfinite(HeightScale) && std::isfinite(HeightBias);
    }
};
static_assert(std::is_trivially_copyable_v<FLandscapeVertexData> && sizeof(FLandscapeVertexData) == 176
    && offsetof(FLandscapeVertexData, QuadsX) == 144 && offsetof(FLandscapeVertexData, Spacing) == 160);

MAHO_BEGIN_SHADER_PARAMETERS(FLandscapeVertexParameters)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_SAMPLED_TEXTURE_2D(VFHeightmap, NearestClamp)
    MAHO_UNIFORM_BUFFER(VFTile, 11)
MAHO_END_SHADER_PARAMETERS()

// DrawIndexed with vertex offset zero. The pipeline owns the 32-bit grid
// index list, including LOD and edge stitching. vertexId = y*(QuadsX+1)+x.
// The same heightfield is used for both transforms. UV0 is tile-local
// binary16 like the CSM/VSM caster input. UV1 addresses atlas texel centers.
struct FLandscapeVertexFactory final : TStandardVertexFactory<FLandscapeVertexFactory, FLandscapeVertexParameters>
{
    static constexpr std::string_view Name = "Landscape";
    static constexpr std::string_view HeightSource = R"glsl(
mat4 VFTileMatrix(uint i) {
    return mat4(uintBitsToFloat(VFTile[i]),      uintBitsToFloat(VFTile[i + 1u]),
                uintBitsToFloat(VFTile[i + 2u]), uintBitsToFloat(VFTile[i + 3u]));
}
float VFHeight(ivec2 texel) {
    return texelFetch(VFHeightmap, texel, 0).r;
}
vec2 VFReadUV(uint vertex, uint channel, vec2 uv0) {
    if (channel == 0u) return uv0;
    if (channel != 1u) return vec2(0);
    uint width = VFTile[9].x + 1u;
    uvec2 texel = VFTile[9].zw + uvec2(vertex % width, vertex / width);
    return (vec2(texel) + 0.5) / vec2(textureSize(VFHeightmap, 0));
}
vec4 VFReadColor(uint vertex, uint channel) { return vec4(1); }
vec4 VFReadData(uint vertex, uint channel) { return vec4(0); }
vec2 VFTileUV(ivec2 grid, uvec2 quads) {
    // A pack/unpack pair can be optimized away on this arithmetic path.
    // Round to ten fraction bits, with 2^-24 as the subnormal step.
    vec2 uv = vec2(grid) / vec2(quads);
    vec2 exponent = uintBitsToFloat(floatBitsToUint(uv) & 0x7f800000u);
    vec2 quantum = max(exponent, vec2(1.0 / 16384.0)) / 1024.0;
    return roundEven(uv / quantum) * quantum;
}
FVertexFactoryOutput GetVertexFactoryOutput(uint vertexId, uint instanceId) {
    uvec2 quads = VFTile[9].xy;
    uint width = quads.x + 1u;
    ivec2 grid = ivec2(vertexId % width, vertexId / width);
    ivec2 offset = ivec2(VFTile[9].zw);
    ivec2 texel = offset + grid;
    vec4 shape = uintBitsToFloat(VFTile[10]);
    vec3 position = vec3(vec2(grid) * shape.xy, VFHeight(texel) * shape.z + shape.w);

)glsl";
    static constexpr std::array<std::string_view, 2> Source{HeightSource, R"glsl(
    // Central differences inside the tile, one-sided at its boundary. Use
    // the actual distance on each axis and never sample another atlas tile.
    ivec2 lo = offset + max(grid - ivec2(1), ivec2(0));
    ivec2 hi = offset + min(grid + ivec2(1), ivec2(quads));
    float dx = VFHeight(ivec2(hi.x, texel.y)) - VFHeight(ivec2(lo.x, texel.y));
    float dy = VFHeight(ivec2(texel.x, hi.y)) - VFHeight(ivec2(texel.x, lo.y));
    vec2 gradient = vec2(dx, dy) * shape.z / (vec2(hi - lo) * shape.xy);
    vec3 normal = normalize(vec3(-gradient, 1.0));
    vec4 tangent = vec4(normalize(vec3(1.0, 0.0, gradient.x)), 1.0);
    FVertexFactoryOutput result = VFTransformVertex(position, position, normal, tangent,
        VFTileUV(grid, quads), VFTileMatrix(0u), VFTileMatrix(4u), VFTile[8].x);
    return result;
}
)glsl"};
};

// One centre sample per vertex. No neighbour or history fetch.
template<bool Clip>
struct TLandscapeDepthFactory final : TStandardVertexFactory<TLandscapeDepthFactory<Clip>, FLandscapeVertexParameters>
{
    static constexpr std::string_view Name = Clip ? "Landscape.PositionUV" : "Landscape.Position";
    static constexpr std::array<std::string_view, 4> Source{
        VertexFactoryDetail::Depth, FLandscapeVertexFactory::HeightSource,
        "vec3 p = (VFTileMatrix(0u) * vec4(position,1)).xyz;\n",
        Clip ? "return VFDepthOutput(p, VFTileUV(grid, quads)); }\n" : "return VFDepthOutput(p, vec2(0)); }\n"};
};
} // namespace Maho
