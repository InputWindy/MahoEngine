// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/Backend.h>
#include <GPUDriven/Lighting.h>
#include <GPUDriven/Visibility.h>
#include <GPUDriven/VirtualGeometry.h>
#include <GPUDriven/Hierarchy.h>
#include <VirtualShadowMap/VirtualShadowMap.h>
#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>

namespace Maho::GPUDriven
{
// Materials are immutable for an attachment. The owner retains all external
// images and registrations until the framework drains and detaches the feature.
// Each slot must name the supplied texture. External images enter in ShaderRead
// state. The owner passes their actual descriptions, including dimensions.
struct FSurfaceImage
{
    FRHITextureHandle Texture{};
    FRHITextureDesc Desc{};
    std::uint32_t BindlessIndex = KInvalidBindlessIndex;
};

enum class ESurfaceModel : std::uint8_t { DefaultLit, StylizedToon, SubsurfaceFoliage, Unlit, WaterOptical };
enum class ESurfaceBlend : std::uint8_t { Opaque, Masked, Translucent };

struct FSurface
{
    FAssetGuid Material{};
    FVec4 Color{1,1,1,1};
    FSurfaceImage Albedo{};
    FSurfaceImage NormalMap{}; // RGB tangent-space normal, sampled in linear space.
    float Roughness = .5f, Metallic = 0;
    ESurfaceModel Model = ESurfaceModel::DefaultLit;
    ESurfaceBlend Blend = ESurfaceBlend::Opaque;
    float AlphaCutoff = .5f; // Masked uses Color.a times the base texture alpha
    FVec4 UVScaleOffset{1,1,0,0};
    FShaderFloat3 Emission{};
    FShaderFloat3 ShadowTint{.25f,.25f,.35f};
    FSurfaceImage ORM{}, EmissionMap{}; // linear multipliers on AO/roughness/metal and emission
};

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
// No translucent casters, HZB, visibility programs (including wind), or lighting.
struct FDepthTarget
{
    FRDGTextureHandle Texture{};
    std::uint32_t X = 0, Y = 0, Width = 0, Height = 0;
    bool ReverseZ = true, Clear = true;
};

class IShadowCasters;

// Borrow during declaration. Direction comes from FView::Sun, clipmap origin
// from Lighting.Camera. The owner observes the submission before reusing the
// provider, and holds all resources until retirement. Each view has its own atlas.
struct FLiveShadows
{
    VirtualShadow::ILiveShadowMap* Provider = nullptr;
    const IShadowCasters* Casters = nullptr;
    VirtualShadow::FClipmapResolution Resolution{};
    VirtualShadow::FShadowFilter Filter{2.e-7f,4,4,1.f};
    std::uint64_t Revision = 0;
    std::span<const VirtualShadow::FBounds> Invalidate;
};

// Publish on the graph blackboard before drawing. The host policy alone
// interprets UserFrameData. The driver borrows the view during
// declaration only. Use relative coordinates and [0,1] clip depth. Color
// views require reverse Z. Depth-only views choose their depth convention.
struct FView
{
    std::shared_ptr<const FScene> Scene;
    FShaderMatrix4 ViewProjection = FVertexObjectData::Identity;
    FShaderFloat4 Sun{0,0,1,0}; // direction towards light, directional weight in [0,1]
    std::uint32_t VisibilityMask = ~0u;
    std::span<const FHeightTexture> Heights;
    std::shared_ptr<const FHierarchy> Hierarchy;
    const FVirtualGeometry* VirtualGeometry = nullptr;
    const FVisibility* Visibility = nullptr;
    const FLighting* Lighting = nullptr;
    const FOcclusion* Occlusion = nullptr;
    const FDepthTarget* DepthOnly = nullptr;
    const FLiveShadows* LiveShadows = nullptr; // mutually exclusive with prebuilt shadows and CSM
    float LodScale = 1.f; // positive, larger values request finer detail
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
    std::span<const FView> Views;
};

// Planned uploads for this graph, excluding uniforms,
// transient material data and external providers. Main view only. No GPU readback.
// Consume the numbers as submitted work only after successful admission.
struct FSceneUploadStats
{
    std::uint64_t ResidentUploadBytes = 0;
    std::uint64_t VertexUploadBytes = 0, IndexUploadBytes = 0;
    // VertexUploadBytes includes the optional tangent stream. The header and
    // domain table count towards ResidentUploadBytes only. Capacity is in bytes.
    // CPU work on the ordinary prefix. File pages encode once during installation.
    std::uint64_t EncodedVertices = 0;
    std::uint64_t TangentUploadBytes = 0, VertexDecodeUploadBytes = 0, QuantizedPoolBytes = 0;
    std::uint64_t GeometryUploadWindows = 0, ResidentBuffersCreated = 0;
    // Device copies include retries, even if no new host data was written.
    // DeviceResidentBytes excludes staging and host-visible table storage.
    std::uint64_t DeviceCopyBytes = 0, DeviceCopyRanges = 0, DeviceResidentBytes = 0;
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
    VirtualShadow::FLiveResult LiveShadow{}; // borrowed only during graph declaration
};

struct FCaptureOutputs
{
    std::vector<FOutput> Views; // same order as FCaptures
};

// One attachment per material service. Calls are serialized on the render
// framework driver. The implementing code must outlive the registration.
class FGPUDrivenRenderFeature final : public IRenderFeature
{
public:
    explicit FGPUDrivenRenderFeature(std::vector<FSurface> Surfaces);
    ~FGPUDrivenRenderFeature() override;
    FGPUDrivenRenderFeature(const FGPUDrivenRenderFeature&) = delete;
    FGPUDrivenRenderFeature& operator=(const FGPUDrivenRenderFeature&) = delete;
    [[nodiscard]] std::string_view GetName() const noexcept override { return "GPUDriven"; }
    [[nodiscard]] bool IsRequired() const noexcept override { return true; }
    [[nodiscard]] bool IsCompatible(const FResolvedRenderCaps& Caps) const noexcept override;
    [[nodiscard]] bool IsReady() const;
    // Driver-only. Valid until the next attach attempt or destruction.
    [[nodiscard]] std::string_view GetAttachError() const noexcept;
    [[nodiscard]] bool WasReleased() const noexcept;
    bool OnAttach(const FRenderContext& Context) override;
    void OnRecord(const FRenderFrameContext& Context) override;
    // On the driver, pass each successful RenderFrame result immediately,
    // before the next declaration. No wait. Also observes attached shadow
    // casters (not the VSM page cache). Without confirmation, staging may
    // repeat since the graph may have failed after admission.
    void Observe(const FRDGExecution& Execution) noexcept;
    void OnDetach(const FRenderContext& Context) noexcept override;
    void OnDeviceFault() noexcept override;
private:
    struct FState;
    std::unique_ptr<FState> State;
};
} // namespace Maho::GPUDriven
