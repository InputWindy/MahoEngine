// Copyright (c) 2026 Maho Engine contributors.
#pragma once

namespace Maho::VirtualShadow
{
// Shared by depth marking and projection. Radius is one quarter of the
// snapped projection width. The caller clamps to the available levels.
inline constexpr char ClipmapSource[] = R"glsl(
float VsmClipmapLod(float distanceFromEye, float radius, vec4 parameters)
{
    float level = log2(max(distanceFromEye / radius, 1.e-8)) + parameters.x + parameters.y;
    return max(level, parameters.w);
}
)glsl";
} // namespace Maho::VirtualShadow
