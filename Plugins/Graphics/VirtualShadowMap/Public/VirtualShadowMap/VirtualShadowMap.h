// Adapted from Maho2 VirtualShadowMap (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <VirtualShadowMap/Types.h>
#include <Material/SurfaceProgram.h>
#include <RenderFramework/IRenderFeature.h>

#include <memory>
#include <string>
#include <vector>

namespace Maho::VirtualShadow
{
struct FConfig
{
    std::uint32_t PoolPagesXY = 8;
    std::uint32_t RetainGraphs = 0; // protect unrequested pages this many more accepted graphs
};

struct FDirectional
{
    FShaderFloat3 Origin{}; // view-relative clipmap pivot
    FShaderFloat3 Direction{0, 0, -1}; // light travel, opposite the shading direction
    std::uint32_t Levels = 1; // up to 17 levels
    float NearRadius = 4, DepthScale = 8, LodBias = 0;
};

struct FLocal
{
    FShaderFloat3 Position{};
    float Radius = 1;
    FShaderFloat3 Direction{0, 0, -1};
    float CosOuter = .5f;
    ELocal Type = ELocal::Point;
    float LodBias = 0;
};

struct FReceiver
{
    FShaderFloat3 Position{};
    // Optional conservative reverse-Z HZB. Normalized pixel footprint in
    // {minU,minV,maxU,maxV}. Zero nearest depth disables culling.
    FShaderFloat4 ScreenRect{};
    float NearestDepth = 0;
};

struct FDepthLevel
{
    std::span<const float> Farthest;
    std::uint32_t Width = 0, Height = 0;
};

struct FRequest
{
    const FDirectional* Sun = nullptr;
    std::span<const FLocal> LocalLights;
    std::span<const FReceiver> Receivers;
    std::span<const FDepthLevel> Occlusion; // finest to coarsest, minimum reverse Z
    std::uint32_t Dilation = 0; // neighboring pages in both directions, [0, 1]
    bool ReceiverMasks = true;
    float PixelScale = .001f, GlobalLodBias = 0;
    // Position-only opaque world-space triangle list. Supply either CPU
    // positions or an RDG storage buffer of packed float3 positions.
    std::span<const FShaderFloat3> Casters;
    FRDGBufferHandle GraphCasters{};
    std::uint32_t VertexCount = 0; // graph buffer only
    // Zero means dynamic, redraw every requested page. Unchanged nonzero
    // revisions permit reuse. For local edits include both the former and
    // current bounds (even outside this graph's requested pages).
    std::uint64_t Revision = 0;
    std::span<const FBounds> Invalidate;
};

struct FStats
{
    std::uint32_t Requested = 0, Reused = 0, Drawn = 0, Evicted = 0, Resident = 0;
    std::uint32_t Occluded = 0, Invalidated = 0;
};

// One entry per marked page, in virtual address order. The graph table is
// dense for shader lookup. Flags and the four receiver words remain sparse.
struct FPage
{
    std::uint32_t Address = 0, Entry = 0, Flags = 0, Mip = 0;
    std::array<std::uint32_t, 4> Mask{};
};

struct FResult
{
    FVirtualShadows Shadows{};
    FRDGBufferHandle MarkedPages{};
    std::span<const FPage> Pages;
    std::span<const std::uint32_t> LocalProjection; // one-based index, first face for a point light
    FStats Stats{};
};

struct FDepthInput
{
    FRDGTextureHandle Depth{}; // reverse D32, R32 float, or R32 uint float bits
    FShaderMatrix4 ClipToWorld{};
    std::uint32_t Dilation = 0;
};

struct FFeedback
{
    // Five words per virtual address. Requested flags then four 16-bit
    // quadrant masks in separate uints. No synchronous host readback.
    FRDGBufferHandle Records{};
    std::uint32_t Count = 0;
};

// One driver, one RDG resource domain, serialized calls. Inputs are borrowed
// only by Record. Output spans are immutable graph snapshots. Supply Shadows
// during declaration of the same graph. Bind the atlas through this provider
// only. One declaration per graph, with one open declaration per provider.
// Use separate providers for independent views that need different atlases.
// After Execute, call Observe even for a pending submission to allow the next
// declaration without waiting. Only Accepted returns true and permits reuse.
// Pending may be observed again before the next declaration. Otherwise the
// next graph clears the pool. An aborted builder, a rejected Execute, or CPU
// retirement releases the declaration automatically. A conflicting Record
// is rejected before adding any pass. Abandon a graph on declaration error.
// Shutdown after drain, or OnDeviceFault instead if draining failed. The
// owner must release the provider while its implementation is still loaded.
class IVirtualShadowMap
{
public:
    virtual ~IVirtualShadowMap() = default;
    [[nodiscard]] virtual bool Record(const FRenderFrameContext&, const FRequest&, FResult&) = 0;
    // Optional later pass over the same graph's actual receiver depth.
    // Use these marks as feedback for streaming, independent of current residency.
    [[nodiscard]] virtual bool MarkDepth(const FRenderFrameContext&, const FResult&,
                                          const FDepthInput&, FFeedback&) = 0;
    [[nodiscard]] virtual bool Observe(const FRDGExecution&) noexcept = 0;
    virtual void Shutdown() noexcept = 0;
    virtual void OnDeviceFault() noexcept = 0;
};

[[nodiscard]] std::unique_ptr<IVirtualShadowMap> Create(const FRenderContext&, const FConfig&, std::string& Error);
// Current-view directional shadows. CPU receiver lists are unnecessary. The
// graph reconstructs visible receivers, assigns pages and emits indexed draws.
// The feedback shader pushes ClipToWorld, the level count and four scalars.
inline constexpr std::uint32_t LivePushConstantBytes =
    sizeof(FShaderMatrix4) + sizeof(std::uint32_t) + 4 * sizeof(float);

// The provider owns its atlas. An instance may have one unobserved recording.
// Same driver, RDG resource domain and stop rules as IVirtualShadowMap.
struct FLiveConfig
{
    std::uint32_t PoolPagesXY = 32;
    std::uint32_t MaxCommands = 1u << 20;
    // Idle pages are evictable immediately. Zero drops them on the next graph.
    std::uint32_t RetainGraphs = 8;
    FMaterialSilhouettes Silhouettes{};
};

// World units (defaults in metres). Resolution follows the current depth
// extent and projection. Every level doubles the previous level's width.
// Keep the last level wide enough for all receivers, and the light-space
// depth interval long enough for elevated or off-screen casters.
struct FClipmapResolution
{
    std::uint32_t Levels = 17;
    float NearRadius = 1.28f;    // finest full width = 4 * radius
    float MinDepthRange = 256;   // minimum half-depth, independent of XY
    float QualityBias = -.5f;    // one step up doubles world texel size
    float Border = .05f;         // fraction of page width, [0,.5]
    float TargetLoad = .85f;     // target share of physical pages, (0,1]
    std::uint32_t MaxPressureLevels = 2;   // [0,4], zero disables dynamic resolution
    // Maximum projected geometric error per shadow texel. Zero keeps the
    // finest representation. Changes invalidate cached depth automatically.
    float MaxGeometryErrorTexels = .5f;
};

struct FLiveRequest
{
    FShaderFloat3 Camera{};
    FShaderFloat3 Direction{0,0,-1}; // light travel
    FClipmapResolution Resolution{};
    FShadowFilter Filter{2.e-7f,4,4,1.f};
    FRDGTextureHandle Depth{}; // single-sample reverse D32 or R32 float
    FShaderMatrix4 ClipToWorld{};
    FPageGeometry Geometry{};
    // A nonzero key identifies all caster geometry, masks and textures.
    // Change it on replacement or invalidate both old and new world bounds.
    std::uint64_t Revision = 0;
    std::span<const FBounds> Invalidate;
    // For a view discontinuity ignore previous resolution pressure on this
    // graph. Valid overlapping page contents remain eligible for reuse.
    bool CameraCut = false;
    float MaterialTime = 0;
    // Target active virtual pages, including reusable pages. Pressure can
    // only use the caller's permitted coarsening levels. Never drop a
    // requested page just to meet this target. Zero requests minimum work.
    std::uint32_t PageTarget = UINT32_MAX;
};

struct FLiveResult
{
    FVirtualShadows Shadows{};
    // First 20 GPU uint32 words, also TransferSrc. 0 issued draws, 1 requested,
    // 2 hits, 3 raster pages, 4 pool misses, 5 incomplete pages discarded,
    // 6 requested draws, 7 submitted triangles, 8 full-resolution requests,
    // 9 applied coarsening levels, 10 dirty levels (mask), 11 previous and
    // 12 target coarsening, 13 idle candidates, 14 evictions from those
    // candidates, 15 consecutive graphs with room to restore resolution,
    // 16 accepted spatial groups (zero for a plain stream), 17 clusters
    // reaching fine page tests, 18 effective page target, 19 demand above
    // that target after resolution selection (including any pool misses).
    // Work totals are modulo 2^32. Missing pages are never published.
    FRDGBufferHandle Counters{};
};

class ILiveShadowMap
{
public:
    virtual ~ILiveShadowMap() = default;
    // Borrow inputs during declaration. Abandon the graph on false.
    [[nodiscard]] virtual bool Record(const FRenderFrameContext&, const FLiveRequest&, FLiveResult&) = 0;
    // A pending result can be observed again. The next live declaration
    // rechecks it once without waiting and rebuilds unless accepted.
    [[nodiscard]] virtual bool Observe(const FRDGExecution&) noexcept = 0;
    virtual void Shutdown() noexcept = 0;
    virtual void OnDeviceFault() noexcept = 0;
};
[[nodiscard]] std::unique_ptr<ILiveShadowMap> CreateLive(const FRenderContext&, const FLiveConfig&, std::string& Error);
} // namespace Maho::VirtualShadow
