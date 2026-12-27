// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/PassParameters.h>

#include <cstdint>
#include <span>

namespace Maho::Shadow
{
// ViewProjection is column-major and preferably unjittered. Use the same
// relative origin for Camera, ViewProjection and caster vertices. Supports
// parallel and perspective views (including infinite far), [0,1] depth,
// either Y orientation and asymmetric frusta, without oblique depth planes.
struct FCascadeProjectionInput
{
    FShaderMatrix4 ViewProjection{};
    FShaderFloat3 Camera{};
    FShaderFloat3 Direction{0, 0, -1}; // Light travel, not direction to the sun.
    // One to four strictly increasing positive view-axis distances from
    // Camera. The first slice starts on the near plane. The last distance
    // is the requested shadow range, independent of the camera far plane.
    std::span<const float> Distances;
    float CasterExtension = 0; // Extra world units towards the light source.
    std::uint32_t TileResolution = 0; // Per cascade, before atlas packing.
    bool ReverseZ = true; // Camera depth only. CSM always stores forward depth.
};

// Pure CPU operation. Thread-safe with independent outputs. Inputs are
// borrowed only during the call. Out must have one element per distance.
// Returns false without changing Out for invalid or unrepresentable inputs.
// On success bind Out as FCascades::WorldToClip through graph declaration.
[[nodiscard]] bool BuildCascadeProjections(const FCascadeProjectionInput& Input,
    std::span<FShaderMatrix4> Out) noexcept;
} // namespace Maho::Shadow
