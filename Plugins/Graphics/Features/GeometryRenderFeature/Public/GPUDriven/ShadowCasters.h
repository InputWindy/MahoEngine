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
// Optional, owned by the producer of a sequence of immutable publications.
// Retains one CPU copy of the most recently built depth inputs. Reset on
// device replacement. Copying branches the sequence. Each view checks its
// own accepted revision before applying a transition, even across branches.
// No GPU resource or scene pointer is retained by this history.
struct FVirtualCasterSnapshot;
struct FVirtualCasterHistory
{
    std::shared_ptr<const FVirtualCasterSnapshot> Last;
    // The caller must change this number if any sampled texture content,
    // sampler or bindless registration changes, including in-place edits.
    // Zero treats all sampled inputs as unknown across publications.
    std::uint64_t ImageRevision = 0;
};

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
// When History is supplied, compare the actual projected geometry and
// material dependencies on publication. History advances only on success.
// Reuse one caster packet across graphs until an input changes. Callers must
// serialize access to the same history and keep the provider code resident.
// Returns null with Error on failure. Allocation exceptions may propagate.
[[nodiscard]] std::unique_ptr<Shadow::IVirtualCasters> CreateVirtualCasters(IRHIResources& Device,
    const FShadowScene& Input, std::string& Error,
    std::span<const FNanoSection> Sections = {}, std::uint32_t MinSpatialClusters = 1024,
    FVirtualCasterHistory* History = nullptr);

// Optional two-phase path for overlapping CPU work with an in-flight packet.
// A draft owns its CPU rows and a snapshot of the comparison baseline. It does
// not allocate GPU buffers or advance History. Keep the device, module and
// referenced textures, descriptions and registrations alive and unchanged.
// Only preparation borrows the input scene and sections. Dropping a draft is
// safe. Publication consumes it even on failure, on the same live device and
// with the same history state (or no history at either call). Publish after
// retiring the prior GPU user to allow exclusive buffer reuse.
struct FVirtualCasterDraft;
struct FDestroyVirtualCasterDraft
{
    void operator()(FVirtualCasterDraft* Draft) const noexcept;
};
using FPreparedVirtualCasters = std::unique_ptr<FVirtualCasterDraft, FDestroyVirtualCasterDraft>;

[[nodiscard]] FPreparedVirtualCasters PrepareVirtualCasters(IRHIResources& Device,
    const FShadowScene& Input, std::string& Error, std::span<const FNanoSection> Sections = {},
    std::uint32_t MinSpatialClusters = 1024, const FVirtualCasterHistory* History = nullptr);
[[nodiscard]] std::unique_ptr<Shadow::IVirtualCasters> PublishVirtualCasters(IRHIResources& Device,
    FPreparedVirtualCasters Draft, std::string& Error, FVirtualCasterHistory* History = nullptr);
} // namespace Maho::GPUDriven
