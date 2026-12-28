// Adapted from Maho2 VirtualShadowMap (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <ShadowRenderFeature/Image.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <span>

namespace Maho { struct FMaterialSilhouettes; }

namespace Maho::VirtualShadow
{
inline constexpr std::uint32_t PageSize = 128, RootPages = 128, Mips = 8, TableStride = 21845;

struct FBounds { FShaderFloat3 Min{}, Max{}; };

// Immutable world-space caster packet for one graph. Storage words are uint32.
// Vertex = xyz float bits + half2 UV. Indices are absolute uint32 (IndexInput).
// Cluster = min.xyz, firstIndex, max.xyz, indexCount, material row,
// world-space self error, parent error, padding. Errors are binary32.
// Keep [self, parent) for the level's world texel budget. Parent zero
// means unbounded. Flat geometry uses two zeros. The producer must
// publish complete cuts, including their coarsest and finest coverage.
// Material = UV scale.xy/offset.xy, opacity, cutoff, bindless albedo (UINT_MAX
// for white), masked bit 0 plus silhouette index in bits 1..31. Zero index
// selects the unmodified position and coverage. All indices must be in range.
// Producers validate the contents and keep images and their registrations alive
// through completion. Textures declares every sampled bindless image to RDG.
// With extended silhouette programs, append FSilhouetteLayout columns to
// Materials: first all material rows (texture slots then float4 values), then
// a prefix of vertex rows (float2 UVs after UV0, float4 colors and float4
// user data). If extra vertex channels are used, all programmed clusters
// must reference indices below ProgramVertexCount. Static geometry needs
// no attribute rows. With no extra channels ProgramVertexCount is zero.
struct FPageGeometry
{
    // Optional bit in a cluster's material row. Preserve coverage, including
    // its vertex channels, but use the original world position for this draw.
    static constexpr std::uint32_t DisableDisplacement = 0x80000000u;
    FRDGBufferHandle Vertices{}, Indices{}, Clusters{}, Materials{};
    std::uint32_t VertexCount = 0, IndexCount = 0, ClusterCount = 0, MaterialCount = 0;
    std::span<const FRDGTextureHandle> Textures;
    // Optional acceleration. Append one cluster-sized summary per contiguous
    // group of 64 clusters (final group may be short). Its box and LOD
    // interval must cover every member. ClusterCount excludes these rows.
    // Zero selects the plain cluster stream, with no extra buffers or passes.
    std::uint32_t ClusterGroupCount = 0;
    // Borrow through declaration. The table must match the attached program.
    // Bounds enclose all animated casters for every time sample. Empty bounds
    // with a program table mean no pages can be reused across time changes.
    const FMaterialSilhouettes* Silhouettes = nullptr;
    std::span<const FBounds> AnimatedBounds{};
    std::uint32_t ProgramVertexCount = 0;
    // A provider may certify that its selected silhouettes never read time.
    // Otherwise an empty animated span with a program requires a full redraw.
    bool TimeInvariant = false;
    // One exact transition between two immutable, nonzero revisions.
    // Include the previous AND current coverage of changes, including
    // removals. A view on any other baseline must rebuild conservatively.
    struct FTransition
    {
        std::uint64_t From = 0, To = 0;
        std::span<const FBounds> Bounds{};
    } Transition{};
};

using Shadow::FImage;

// Same 176-byte row layout as the Maho2 virtual shadow map producer.
// WorldToShadowUv maps relative positions to [0,1] UV and reverse Z.
struct FShadowProjection
{
    FShaderMatrix4 WorldToShadowUv{};
    FShaderMatrix4 ShadowViewToClip{};
    std::array<std::uint32_t, 4> Meta{}; // page table base, mip, level texels, flags
    FShaderFloat4 Params{};              // LOD bias, global bias, clipmap level, orthographic minimum LOD
    FShaderFloat4 LightParams{};         // xyz origin, w radius
};

enum class ELocal { Point, Spot };

// Distances are in the same units as the shadow projections. Directional
// visibility follows the apparent angular diameter of the sun in degrees.
struct FShadowFilter
{
    float DepthBias = .0005f; // minimum bias in reverse-Z units
    std::uint32_t Rays = 0;   // 0 = hard shadow, [1,16] = SMRT
    std::uint32_t Steps = 4;  // samples per ray, in addition to the shared receiver
    float RayNear = .1f;      // minimum trace length
    float SlopeClamp = 2;     // maximum receiver slope in light space
    float SourceAngle = .5357f; // [0,90], 0 = punctual
    float RayLengthScale = 1; // max(RayNear, view distance * scale), cone radius capped at one page
    float LocalSourceRadius = 0; // point/spot emitter radius, 0 = punctual

    [[nodiscard]] bool IsValid() const noexcept
    {
        return DepthBias >= 0 && DepthBias < 1 && Rays <= 16 && Steps >= 1 && Steps <= 32
            && RayNear > 0 && std::isfinite(RayNear) && SlopeClamp > 0 && std::isfinite(SlopeClamp)
            && SourceAngle >= 0 && SourceAngle <= 90 && RayLengthScale >= 0 && std::isfinite(RayLengthScale)
            && LocalSourceRadius >= 0 && std::isfinite(LocalSourceRadius);
    }
};

// Projection I has Meta[0] = I * TableStride. Both CPU and graph tables
// contain exactly TableStride words per projection, eight consecutive
// square levels of 128, 64, ... 1 page per side. For a live directional
// clipmap all sun projections set Meta[3] bit 4 (0x10). Only mip 0 is
// sampled in these levels. Word TableStride-1 of the FIRST projection
// instead contains the graph's uint pressure shift [0,4] in whole levels.
// Other tables use no pressure word and retain their usual mip layout.
struct FVirtualShadows
{
    std::span<const FShadowProjection> Projections;
    std::span<const std::uint32_t> PageTable; // 128 x 128 mip-zero pages per projection, then coarser mips
    FRDGBufferHandle GraphPageTable{}; // alternatively provide a graph-local table, never both
    FImage PhysicalPool{}; // R32_UInt, floatBitsToUint(reverse Z), 128 x 128 texels per page
    std::uint32_t SunLevels = 0;  // first N projections form the directional clipmap
    float NearRadius = 1;
    float PixelScale = .001f; // local-light mip selection, same as the producer
    FShadowFilter Filter{};
    // Per-view sampling only. Zero for a cut or no temporal history. Each
    // component in [-0.5,0.5] pixels. Never part of the persistent page key.
    FShaderFloat2 JitterPixels{};
};

static_assert(sizeof(FShadowProjection) == 176);
} // namespace Maho::VirtualShadow
