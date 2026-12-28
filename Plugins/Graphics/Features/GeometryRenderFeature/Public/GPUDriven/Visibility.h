// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/Backend.h>

namespace Maho::GPUDriven
{
struct FVisibility
{
    // Zero selects hardware only. 1..64 enables fixed-point software raster
    // for small, unclipped draws. Requires 64-bit storage buffer atomics.
    std::uint32_t SoftwareExtent = 0;
    FShaderFloat3 Camera{}; // relative to the scene origin
    float NearDistance = .1f; // distance represented by the first log2 bin
    // Emit exact per-material pixel ranges and resolve their compact list
    // instead of the 8x8 active tiles. Multiple opaque programs always use
    // these bins so each invocation executes exactly one surface program.
    bool bShadeBinning = false;
};

// Per-graph, per-phase results of the rigid visibility path. No CPU readback.
// Ids = {visible row + 1, triangle in section}. Zero is background.
// MaterialBins = 32 material groups x 8 log distance buckets of uint4
// {pixel count, raster route mask (1 hardware, 2 software), 0, 0}. The
// following uint4 is {active bins, tile/bin pairs, pixels, software pixels}.
// TileBins = one uint per screen tile reserved for the compact active tile
// list, followed by {tile, bin} uint pairs. Tiles are 8x8, row major.
// SoftwareDepth contains atomic reverse-Z and ID pairs when enabled.
struct FVisibilityOutput
{
    FRDGTextureHandle Ids{};
    FRDGBufferHandle MaterialBins{}, TileBins{}, SoftwareDepth{}, RasterCommands{};
    // {SW dispatch xyz, HW count, HW gather dispatch xyz, SW count, HW draw windows...}
    FRDGBufferHandle ClusterArguments{};
    // Optional compact material bins. ShadeBins starts with 12 counters
    // followed by one 8-word record per physical material row. ShadePixels
    // holds the compact linear pixel addresses, grouped by surface program.
    // ShadeArguments starts with ResolveProgramCount indexed point draws
    // (five words each), then one uint4 dispatch per physical material slot.
    // Each point index is a linear pixel address. Empty programs draw zero.
    // DispatchIndirect uses 64 lanes, flattened group = x + y * NumWorkGroups.x.
    // Check each lane against the row pixel count in ShadeBins[12+8*row].
    // The range begins at ShadeBins[14+8*row]. Rows can span multiple Y groups.
    FRDGBufferHandle ShadeBins{}, ShadePixels{}, ShadeArguments{};
    std::uint32_t ShadeCapacity = 0;
    std::uint32_t ResolveProgramCount = 0;
};
} // namespace Maho::GPUDriven
