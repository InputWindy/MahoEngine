// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>

namespace Maho::GPUDriven
{
// A declaration selects output streams. Unselected streams are borrowed.
// A producer can fuse independent calculations in one compute dispatch.
enum class EGeometryStream : std::uint32_t
{
    Objects = 1, Candidates = 2, Vertices = 4, Indices = 8
};
constexpr EGeometryStream operator|(EGeometryStream A, EGeometryStream B) noexcept
{
    return static_cast<EGeometryStream>(static_cast<std::uint32_t>(A) | static_cast<std::uint32_t>(B));
}

// Capacities belong to the immutable scene. FRDG handles are graph-local.
// Objects: FVertexObjectData, Candidates: FCandidate, Vertices:
// FQuantizedVertexLayout, Indices: local uint32. Zero VisibilityMask removes
// an item. IndexCount is a multiple of three within its published window.
// Preserve draw, batch, material, intent and LOD identities. Bounds must
// enclose the final displaced shape. A mask can only lose bits.
struct FGeometryStreams
{
    FRDGBufferHandle Objects, Candidates, Vertices, Indices;
    std::uint32_t ObjectCount{}, CandidateCount{}, VertexCount{}, IndexCount{};
    // Motion only. Last accepted compatible graph, zero without velocity
    // or if no correspondence was declared. Not a simulation clock.
    std::uint64_t PreviousGraphId{};
};

// A compact producer reads the immutable full input and writes dense rows
// [0,Count) for each selected stream. Row i replaces input First+i. Every
// row in the interval must be supplied on every call, including dead slots.
// Draw.ObjectIndex and all other identities remain in full-scene coordinates.
struct FGeometryRowRange
{
    std::uint32_t First{}, Count{};
    bool operator==(const FGeometryRowRange&) const noexcept = default;
};
struct FGeometryWriteRanges
{
    FGeometryRowRange Objects{}, Candidates{};
    bool operator==(const FGeometryWriteRanges&) const noexcept = default;
};

// Borrowed on the declaration thread, once per scene graph, before culling.
// Write every selected output. Do not mutate inputs or retain handles.
// Return false to reject the graph. Publish persistent simulation state only
// after acceptance of the graph's submission ticket. No per-draw callbacks.
class IGeometryOperation
{
public:
    virtual ~IGeometryOperation() = default;
    [[nodiscard]] virtual EGeometryStream Outputs() const noexcept = 0;
    // Empty selects whole streams as before. Only the first operation may
    // request compact output, and only for Objects and/or Candidates. Out's
    // counts reflect the compact buffers. Subsequent operations receive full
    // streams. Costs one full private table per selected stream per active
    // flight slot. Changing the resident packet or ranges rebuilds that slot.
    [[nodiscard]] virtual FGeometryWriteRanges WriteRanges() const noexcept { return {}; }
    // Candidate writers may opt into CPU sorting and spatial hierarchies
    // when they preserve the published centers and conservative extents.
    [[nodiscard]] virtual bool PreservesBounds() const noexcept { return false; }
    // Skin, spline and landscape transforms are uniforms. When writing the
    // object table of a mixed scene explicitly preserve these rows.
    [[nodiscard]] virtual bool PreservesFixedObjects() const noexcept { return false; }
    [[nodiscard]] virtual bool Record(const FRenderFrameContext&, const FGeometryStreams& In,
                                      const FGeometryStreams& Out) const = 0;
};
} // namespace Maho::GPUDriven
