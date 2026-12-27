// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/Backend.h>

namespace Maho::GPUDriven
{
// Programs apply to opaque rigid sections by material GUID, on either raster
// path. Wind is object-local. Publish conservative bounds covering displacement
// (at most 1.5 * abs(amplitude) before the instance transform).
struct FProgrammableMaterial
{
    FAssetGuid Material{};
    FShaderFloat4 Wind{}; // amplitude, spatial frequency, radians/sec, phase
    FShaderFloat3 Direction{1, 0, 0};
    float AlphaClip = 0;
    std::uint32_t Width = 0, Height = 0;
    std::span<const std::uint8_t> Mask; // optional R8, point sampled with clamped UV0
};

struct FVisibility
{
    // Zero selects hardware only. 1..64 enables fixed-point software raster
    // for small, unclipped draws. Requires 64-bit storage buffer atomics.
    std::uint32_t SoftwareExtent = 0;
    FShaderFloat3 Camera{}; // relative to the scene origin
    float NearDistance = .1f; // distance represented by the first log2 bin
    float TimeSeconds = 0;
    std::span<const FProgrammableMaterial> Programs;
    // Emit exact per-material pixel ranges and resolve their compact list
    // instead of the 8x8 active tiles. Useful for material-specific consumers.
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
    // Optional 4-pass material bins. ShadeBins starts with 12 counters
    // followed by one 8-word record per physical material row. ShadePixels
    // holds the compact linear pixel addresses. ShadeArguments starts with
    // the resolve draw and carries uint4 dispatch commands from word 5.
    // DispatchIndirect uses 64 lanes, flattened group = x + y * NumWorkGroups.x.
    // Check each lane against the row pixel count in ShadeBins[12+8*row].
    // The range begins at ShadeBins[14+8*row]. Rows can span multiple Y groups.
    FRDGBufferHandle ShadeBins{}, ShadePixels{}, ShadeArguments{};
    std::uint32_t ShadeCapacity = 0;
};
} // namespace Maho::GPUDriven
