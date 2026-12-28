// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/VirtualGeometry.h>
#include <GPUDriven/ShadowScene.h>
#include <ShadowRenderFeature/VirtualCasters.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace Maho
{
class IRHIResources;
}

namespace Maho::GPUDriven
{
// The optional sections bind the same object-space NanoMesh hierarchy
// as BuildNanoMeshTree, before expanding the source scene. Supply complete
// resident positions, indices, cluster records and UV0 for masks. NormalizedError
// and OneSided are camera policies and never affect shadow coverage.
// Each selected candidate may have either a DAG or authored LODs.
// Borrow scene and surface rows only during this synchronous call. Mask is
// independent of the camera mask. Authored LOD hints refer to a 1024-pixel
// reference view. NanoMesh uses world errors instead. Each directional level
// selects independently. Translucent sections do not cast. Use the source scene before a virtual
// cut. Landscape casters require matching CPU height samples. The caller supplies the actual
// ShaderRead texture descriptions and matching live bindless slots. Rebuild
// and invalidate cached shadows when any contributing input changes.
// MinSpatialClusters enables Morton grouping at that many published clusters.
// Each group of at most 64 adds one 48-byte bounds row. Set to zero to keep
// the linear stream, e.g. when all bounds overlap or the table is at capacity.
// Returns null with Error on failure. Allocation exceptions may propagate.
[[nodiscard]] std::unique_ptr<Shadow::IVirtualCasters> CreateVirtualCasters(IRHIResources& Device,
    const FShadowScene& Input, std::string& Error,
    std::span<const FNanoSection> Sections = {}, std::uint32_t MinSpatialClusters = 1024);
} // namespace Maho::GPUDriven
