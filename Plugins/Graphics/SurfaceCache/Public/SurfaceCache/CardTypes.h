// Adapted from Maho2 SurfaceCache (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RDG/PassParameters.h>
#include <array>
#include <cstdint>

namespace Maho::SurfaceCache
{
// World-space SurfaceCache card, in the original 112-byte upload format.
// Lookup for each of the six directions packs first | (count << 16).
struct FSurfaceCard
{
    FShaderFloat4 CenterExtentZ{};
    FShaderFloat4 WorldAxisXExtentX{1, 0, 0, 1};
    FShaderFloat4 WorldAxisYExtentY{0, 1, 0, 1};
    FShaderFloat4 WorldAxisZ{0, 0, 1, 0};
    FShaderFloat4 WorldOrigin{};
    FShaderFloat4 AtlasRect{}; // x,y, width,height in texels (zero height means square)
    std::array<std::uint32_t, 4> Meta{0, 0, 0, 3}; // resolution, direction, object, valid | uploaded
};

struct FSurfaceCardSet
{
    FShaderFloat4 WorldBoundsCenter{};
    // xyz: object half-extents. Optional w: world-space sampling radius
    // about WorldBoundsCenter for depth tolerance in (0,1]. Zero disables
    // sphere rejection. Include every card and its full tolerance band.
    FShaderFloat4 WorldBoundsExtent{};
    std::array<std::uint32_t, 4> Meta{0, 0, 0, 1}; // object, count, first, valid
    std::array<std::uint32_t, 8> Lookup{};
};

// Read-only graph-local views. Card and object counts must match the table sizes.
// For IndexedObjects upload FCardLookup::Packet() in Objects and preserve
// ObjectCount. Otherwise Objects is exactly ObjectCount plain object records.
// The sky cube holds linear radiance, with six faces per mip, ordered +X/-X/+Y/-Y/+Z/-Z.
struct FBinding
{
    FRDGBufferHandle Cards{}, Objects{};
    FRDGTextureHandle Radiance{}, Depth{}, SkyCube{};
    std::uint32_t CardCount{}, ObjectCount{};
    std::array<FShaderFloat3, 9> SkySH{};
    bool IndexedObjects = false;
    // Nonzero only with explicit permission to present older lighting.
    std::uint32_t DeferredCards{}, OldestDeferred{};
};

static_assert(sizeof(FSurfaceCard)==112 && sizeof(FSurfaceCardSet)==80);
} // namespace Maho::SurfaceCache
