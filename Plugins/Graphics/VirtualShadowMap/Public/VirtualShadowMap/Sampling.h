// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <VirtualShadowMap/Types.h>

namespace Maho { class FRDGGraphView; }

namespace Maho::VirtualShadow
{
inline constexpr std::uint32_t MaxSamplingProjections = 41;
inline constexpr std::uint32_t SamplingRows = 4 + MaxSamplingProjections*6;

MAHO_BEGIN_SHADER_PARAMETERS(FSamplingInputs)
    MAHO_UNIFORM_BUFFER(VsmData, SamplingRows)
    MAHO_READ_BUFFER(VsmPageTable)
    MAHO_SAMPLED_UINT_TEXTURE_2D(VsmPhysicalDepth, NearestClamp)
MAHO_END_SHADER_PARAMETERS()

// Include FSamplingInputs in the pass and append this GLSL after Parameters.glsl.
// VsmSunVisibility(vec3 world, vec3 unitNormal, vec2 pixel) and
// VsmLocalVisibility(uint firstProjection, vec3 world, vec2 pixel) return [0,1].
// Local indices are one-based, zero disables the shadow. Pixel coordinates
// rotate the sampling pattern, so no frame index or temporal resolve is needed.
[[nodiscard]] const char* SamplingSource();

// Check a non-zero local index against its emitter during declaration.
// The primary point-light face is +X. BindSampling verifies the complete
// projection packet once, independently of the number of consumers.
[[nodiscard]] bool MatchesLocalLight(const FVirtualShadows&, std::uint32_t FirstProjection, ELocal,
                                     const FShaderFloat3& Position, float Radius) noexcept;

// Declare on the graph's driver thread, consuming the producer's frozen data
// during this call. Inputs are valid for this graph only. The caller retains
// external images through completion. On false or exception abandon the graph.
// Directional levels share an orthogonal basis with increasing reverse depth
// toward the sun. Each level can have its own origin and depth interval.
[[nodiscard]] bool BindSampling(FRDGGraphView&, const FRHICapabilities&, const FVirtualShadows&, FSamplingInputs&);
} // namespace Maho::VirtualShadow
