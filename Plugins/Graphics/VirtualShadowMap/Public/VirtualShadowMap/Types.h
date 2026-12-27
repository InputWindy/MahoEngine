// Adapted from Maho2 VirtualShadowMap (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RDG/PassParameters.h>

#include <array>
#include <cstdint>
#include <span>

namespace Maho::VirtualShadow
{
inline constexpr std::uint32_t PageSize = 128, RootPages = 128, Mips = 8, TableStride = 21845;

// Immutable world-space caster packet for one graph. Storage words are uint32.
// Vertex = xyz float bits + half2 UV. Indices are absolute uint32 (IndexInput).
// Cluster = min.xyz, firstIndex, max.xyz, indexCount, material row, three pads.
// Material = UV scale.xy/offset.xy, opacity, cutoff, bindless albedo (UINT_MAX
// for white), masked flag. All index/range values must fit the supplied arrays.
// Producers validate the contents and keep images and their registrations alive
// through completion. Textures declares every sampled bindless albedo to RDG.
struct FPageGeometry
{
    FRDGBufferHandle Vertices{}, Indices{}, Clusters{}, Materials{};
    std::uint32_t VertexCount = 0, IndexCount = 0, ClusterCount = 0, MaterialCount = 0;
    std::span<const FRDGTextureHandle> Textures;
};

// A sampled external image starts in ShaderRead. Its owner retains the image
// through completion of every graph using it. Or provide one graph-local image
// from an earlier pass via the blackboard. Only one form may be set.
struct FImage
{
    FRHITextureHandle Texture{};
    FRHITextureDesc Desc{};
    FRDGTextureHandle GraphTexture{};
};

// Same 176-byte row layout as the Maho2 virtual shadow map producer.
// WorldToShadowUv maps relative positions to [0,1] UV and reverse Z.
struct FShadowProjection
{
    FShaderMatrix4 WorldToShadowUv{};
    FShaderMatrix4 ShadowViewToClip{};
    std::array<std::uint32_t, 4> Meta{}; // page table base, mip, level texels, flags
    FShaderFloat4 Params{};              // LOD bias, global bias, clipmap level, ray length
    FShaderFloat4 LightParams{};         // xyz origin, w radius
};

// Projection I has Meta[0] = I * TableStride. Both CPU and graph
// tables contain exactly TableStride words per projection, eight
// consecutive square levels of 128, 64, ... 1 page per side.
struct FVirtualShadows
{
    std::span<const FShadowProjection> Projections;
    std::span<const std::uint32_t> PageTable; // 128 x 128 mip-zero pages per projection, then coarser mips
    FRDGBufferHandle GraphPageTable{}; // alternatively provide a graph-local table, never both
    FImage PhysicalPool{}; // R32_UInt, floatBitsToUint(reverse Z), 128 x 128 texels per page
    std::uint32_t SunLevels = 0;  // first N projections form the directional clipmap
    float NearRadius = 1;
    float DepthBias = .0005f;
    std::uint32_t Rays = 0;       // zero selects single-tap, [1,16] selects SMRT
    std::uint32_t Steps = 4;
    float RayNear = .1f;
    float SlopeClamp = 2;
    float PixelScale = .001f;
};

static_assert(sizeof(FShadowProjection) == 176);
} // namespace Maho::VirtualShadow
