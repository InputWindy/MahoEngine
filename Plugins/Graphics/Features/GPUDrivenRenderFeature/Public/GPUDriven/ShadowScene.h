// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/Surface.h>

namespace Maho::GPUDriven
{
// Base mip, row-major red channel before the tile's height scale and bias.
// Resolve from the same asset version as the camera. Never read a GPU texture
// back to construct a caster packet.
struct FShadowHeights
{
    FAssetGuid Heightmap{};
    std::uint32_t Width = 0, Height = 0;
    std::span<const float> Samples;
};

// Build one immutable scene from FSceneInput, including the Gameplay snapshot.
// Both adapters borrow its arrays and these spans only during creation. Mask
// selects casters independently of the receiver or camera visibility mask.
// For matching coverage register a shared mask's VSM bindless slot with
// LinearClamp (the CSM sampler). The slot's sampler cannot be queried here.
// Recreate on changed content, texture registrations, mask or relative origin.
struct FShadowScene
{
    const FScene& Scene;
    std::span<const FSurface> Surfaces;
    std::uint32_t Mask = ~0u;
    std::span<const FShadowHeights> Heights{};
};
} // namespace Maho::GPUDriven
