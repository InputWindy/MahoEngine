// Adapted from Maho2 GPUDriven and VirtualShadowMap 73e19235e358,
// copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#pragma once

namespace Maho::GPUDriven::LightingShaders
{
inline constexpr char Header[] = R"glsl(#version 460
#include <Maho/Parameters.glsl>
)glsl";


inline constexpr char GridSlice[] = R"glsl(
uint sliceOf(float w, float nearPlane, float scale) {
    return uint(clamp(floor(log(max(w,nearPlane)/nearPlane)*scale),0.0,23.0));
}
)glsl";
} // namespace Maho::GPUDriven::LightingShaders
