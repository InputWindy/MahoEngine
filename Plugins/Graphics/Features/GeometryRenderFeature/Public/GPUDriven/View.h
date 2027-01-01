// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/Surface.h>
#include <GPUDriven/GeometryOperation.h>
#include <GPUDriven/Lighting.h>
#include <GPUDriven/Visibility.h>
#include <GPUDriven/VirtualGeometry.h>
#include <GPUDriven/Hierarchy.h>
#include <Material/SurfaceResources.h>
#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>

namespace Maho::GPUDriven
{
struct FHeightTexture
{
    FAssetGuid Heightmap{};
    FRHITextureHandle Texture{};
    FRHITextureDesc Desc{};
};

// A graph-local depth-only view. Clear applies to the whole texture.
// Set Clear only on the first tile. Keep one depth convention per atlas.
// Zero X/Y/Width/Height selects
// the whole texture. Forward depth clears to one, reverse depth to zero.
// Opaque geometry needs no fragment stage. Masked casters use alpha clip.
// Opaque and masked casters use the same timed WPO and coverage as color.
// No translucent casters, HZB, visibility reconstruction or lighting.
struct FDepthTarget
{
    FRDGTextureHandle Texture{};
    std::uint32_t X = 0, Y = 0, Width = 0, Height = 0;
    bool ReverseZ = true, Clear = true;
    // A shadow atlas selects casters independently of camera visibility.
    // Set false for a plain main/capture depth prepass.
    bool Shadow = true;
};

// Publish on the graph blackboard before drawing. The host policy alone
// interprets UserFrameData. The driver borrows the view during
// declaration only. Use relative coordinates and [0,1] clip depth. Color
// views require reverse Z. Depth-only views choose their depth convention.
template<bool Resolve> struct TResolveMode {};
template<class TPolicy> struct TShadingMode {};
template<bool History> struct THistoryMode {};

// Admission limits per immutable scene packet (shared by captures). Includes
// all referenced material mips, even for currently hidden sections. The owner
// may supply another packet after a rejection. Never drops a draw or evicts
// externally owned images. Does not count in-flight older packets or staging.
struct FResidencyLimits
{
    std::uint64_t DeviceGeometryBytes = UINT64_MAX;
    std::uint64_t MaterialTextureBytes = UINT64_MAX;
    // Prepare private host-visible object and candidate storage in each
    // visited slot for incremental rigid scenes. Off keeps static packets
    // shared between slots. Never reserves storage for virtual cuts.
    bool bReserveInstanceTables = false;
    // For spatial hierarchies (excluding virtual cuts), keep objects,
    // candidates and draw windows on device. These allocations count
    // against DeviceGeometryBytes. Off retains host-visible tables.
    bool bDeviceHierarchyTables = false;
};

// Optional sorted-alpha permutation after world-space generation. The
// recording is per colour view, inside the same graph as geometry and cull.
// Indices are eligible FCandidate IDs in increasing order. Read only the
// supplied inputs. Write a complete permutation into Output, one uint per
// ID. The draw path requires one rigid batch and one material program.
struct FOrderInputs
{
    FShaderMatrix4 ViewProjection;
    FRDGBufferHandle Objects, Candidates, Indices;
    std::uint32_t Count;
};
class ITranslucentOrder
{
public:
    virtual ~ITranslucentOrder() = default;
    [[nodiscard]] virtual bool Record(const FRenderFrameContext&, const FOrderInputs&,
        FRDGBufferHandle Output) const = 0;
};

struct FView
{
    static constexpr bool bDeclarationOnly = true;
    std::shared_ptr<const FScene> Scene;
    FShaderMatrix4 ViewProjection = FVertexObjectData::Identity;
    FShaderFloat4 Sun{0,0,1,0}; // direction towards light, directional weight in [0,1]
    std::uint32_t VisibilityMask = ~0u;
    std::span<const FHeightTexture> Heights;
    std::shared_ptr<const FHierarchy> Hierarchy;
    const FVirtualGeometry* VirtualGeometry = nullptr;
    const FVisibility* Visibility = nullptr;
    const FLighting* Lighting = nullptr;
    FOcclusion* Occlusion = nullptr; // Borrowed on the driver during declaration.
    const FDepthTarget* DepthOnly = nullptr;
    FResidencyLimits Residency{}; // Main view controls admission for the entire graph.
    float LodScale = 1.f; // positive, larger values request finer detail
    float MaterialTime = 0; // Same frozen instant for every view and shadow.
    // Forward-only direct views have no separate lighting or visibility camera.
    FShaderFloat3 DirectCamera{};
    // Explicit upstream graph snapshots for this view. A material cannot
    // sample the targets of the pass that is currently drawing it.
    FMaterialResources Resources{};
    // For an indirect-light capture use contributor eligibility instead
    // of the regular camera channel. A shadow depth target takes priority.
    bool IndirectCapture = false;
    // Shared by all captures. Empty capture declarations inherit the main
    // operations. Set a nonzero continuity key only when the final object
    // matrices reconstruct the previous surface from the current vertices.
    // Change the key when replacing identities or topology. Zero rejects
    // motion across frames with generated geometry.
    std::span<const IGeometryOperation* const> Operations{};
    std::uint64_t GeometryHistoryKey{};
    // Null keeps the existing CPU order by immutable section centre.
    // Borrowed for declaration only. Each colour capture selects its own.
    const ITranslucentOrder* TranslucentOrder = nullptr;
    [[nodiscard]] Gameplay::ERenderParticipation Purpose(std::size_t ViewIndex) const noexcept
    {
        using E = Gameplay::ERenderParticipation;
        if (DepthOnly && DepthOnly->Shadow) return E::CastShadow;
        if (IndirectCapture) return E::ContributeGI;
        return ViewIndex ? E::Capture : E::MainView;
    }
    [[nodiscard]] FShaderFloat4 MaterialEye() const noexcept
    {
        const auto& Eye = Lighting ? Lighting->Camera : Visibility ? Visibility->Camera : DirectCamera;
        return {Eye[0], Eye[1], Eye[2], 0};
    }
};

// Optional second blackboard entry. Each capture shares the primary scene
// and chooses its own camera and layer mask. Depth-only views run first,
// in list order, so their atlas can feed the main view's CSM. Color views
// use the primary extent and choose their own lighting and history.
// Use the primary hierarchy or omit it. Virtual scenes require the same
// immutable cut for every view, with independent feedback destinations.
// Histories and feedback destinations must not alias another view. Outputs
// are transient and may be culled when no downstream pass needs them.
struct FCaptures
{
    static constexpr bool bDeclarationOnly = true;
    std::span<const FView> Views;
};

// Planned uploads for this graph, excluding uniforms,
// transient material data and external providers. Main view only. No GPU readback.
// Consume the numbers as submitted work only after successful admission.
struct FSceneUploadStats
{
    // Unique referenced external material images, tightly packed mip bytes.
    std::uint64_t MaterialTextureBytes = 0;
    std::uint32_t MaterialTextures = 0;
    std::uint64_t ResidentUploadBytes = 0;
    std::uint64_t VertexUploadBytes = 0, IndexUploadBytes = 0;
    // VertexUploadBytes includes the optional tangent stream. The header and
    // domain table count towards ResidentUploadBytes only. Capacity is in bytes.
    // CPU work on the ordinary prefix. File pages encode once during installation.
    std::uint64_t EncodedVertices = 0;
    std::uint64_t TangentUploadBytes = 0, VertexDecodeUploadBytes = 0, QuantizedPoolBytes = 0;
    std::uint64_t GeometryUploadWindows = 0, ResidentBuffersCreated = 0;
    // CPU rows inspected. Page identity checks do not visit their rows.
    std::uint64_t HistoryRowsCompared = 0, CandidateRowsPlanned = 0;
    std::uint64_t ObjectRowsCompared = 0, CandidateRowsCompared = 0;
    // Device copies include retries, even if no new host data was written.
    // DeviceResidentBytes excludes staging and host-visible table storage.
    std::uint64_t DeviceCopyBytes = 0, DeviceCopyRanges = 0, DeviceResidentBytes = 0;
    // Sum of declared transient outputs before any RDG storage reuse.
    std::uint64_t GeneratedBytes = 0;
};

// Shared images are in FRenderViews. This entry contains only GPUDriven data.
// Graph-local handles for downstream passes. Counts has one uint per batch.
// No draw statistics are read back on the render path. Counts and
// LateCounts describe the primary bucket. Direct colour raster includes
// masked draws, even with a visibility request when there is no rigid opaque
// work to resolve. Depth-only and actual visibility resolves count opaque
// only, excluding their separate alpha-test passes. TranslucentCount is
// absent for an empty ordered subset, otherwise it counts GPU survivors.
struct FOutput
{
    FRDGBufferHandle Counts{}, Visible{}, Commands{};
    std::uint32_t BatchCount = 0;
    FRDGTextureHandle Pyramid{};
    FRDGBufferHandle TranslucentCount{}; // optional, one uint after ordered GPU culling
    FRDGBufferHandle HierarchyMask{}, LateCounts{}, LateVisible{}, LateCommands{};
    FVirtualGeometryOutput VirtualGeometry{};
    FVisibilityOutput Visibility{}, LateVisibility{};
    FLightingOutput Lighting{};
    FSceneUploadStats Uploads{};
};

struct FCaptureOutputs
{
    std::vector<FOutput> Views; // same order as FCaptures
};

} // namespace Maho::GPUDriven
