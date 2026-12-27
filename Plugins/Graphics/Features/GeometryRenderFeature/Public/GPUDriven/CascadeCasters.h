// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/ShadowScene.h>
#include <ShadowRenderFeature/CascadeDepth.h>

namespace Maho::GPUDriven
{
// Build once per change on the device driver. Masked sections sample
// clamp-filtered RGBA; no bindless slot is needed. Landscape requires CPU
// height samples. Translucent sections do not cast. Use authored LODs on
// the base scene, before any camera-specific NanoMesh cut.
// Returns null with Error on failure. Allocation exceptions may propagate.
[[nodiscard]] std::unique_ptr<Shadow::ICascadeCasters> CreateCascadeCasters(
    IRHIResources& Device, const FShadowScene& Input, std::string& Error);
} // namespace Maho::GPUDriven
