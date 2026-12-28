// Adapted from Maho2 SurfaceCache (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <SurfaceCache/CardTypes.h>
#include <SurfaceCache/CardLookup.h>
#include <SurfaceCache/ScreenSpace.h>
#include <Math/IMath.h>
#include <RenderFramework/IRenderFeature.h>
#include <bit>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Maho::SurfaceCache
{
// Positions and normals use the same world-relative space as the consuming view.
// One entry per capture material. Indices are triangles. Normals may be omitted.
struct FMesh
{
    std::uint32_t Id{};
    std::span<const FVec3> Positions, Normals;
    std::span<const std::uint32_t> Indices;
    FVec3 BaseColor{.8f,.8f,.8f}, Emissive{};
    float Opacity = 1;
    std::uint32_t Resolution = 128; // power of two in [16,128]
    bool TwoSided{}, Clustered{};
};

// Immutable after baking. Per-card bytes are contiguous sqrt-albedo/opacity,
// encoded normal/coverage, linear emissive (all RGBA8), then depth (R16F).
// A depth of 1 denotes empty space. A card occupies one rectangular subpage.
struct FCapture
{
    std::uint32_t Edge{}, PhysicalPages{};
    std::vector<FSurfaceCard> Cards;
    std::vector<FSurfaceCardSet> Objects;
    std::vector<std::byte> Texels;
    FCardLookup Lookup;
};

struct FSkyDome
{
    FVec3 ZenithColor{.32f,.52f,.95f}, HorizonColor{.78f,.84f,.92f}, GroundColor{.16f,.14f,.12f};
    FVec3 SunDirection{.6f,.35f,.72f}, SunDiskColor{1,.94f,.82f};
    float SunDiskIntensity = 6, SunDiskSharpness = 64;
};

struct FSky
{
    std::uint32_t Edge{};
    std::vector<std::uint16_t> Cube; // RGBA16F, mip-major
    std::array<FShaderFloat3,9> SH{};
};

struct FLight
{
    FShaderFloat3 Position{};
    float Radius = 1;
    FShaderFloat3 Radiance{};
    float CosOuter = -1; // point light
    FShaderFloat3 Direction{0,0,-1};
    float CosInner = 1;
    bool operator==(const FLight&) const noexcept = default;
};

struct FFeedback
{
    std::uint32_t Card{}, Hits{};
};

// To retain the cache across graphs create each texture once using Describe.
// One provider owns the update history of one atlas. The caller owns all
// textures through retirement. Only the provider may write to these textures.
// Without supplied storage, Record allocates a single-graph transient set.
// A binding refers to the images, not a copy of their pixels. Views may
// share the same binding. If views need different updates in the same
// graph, use independent sets and providers. Execute graphs using the same
// set in dependency order in one RDG service.
enum class ELayer : unsigned { Albedo, Normal, Emissive, Depth, Radiance, Frames, Moments, Sky, Count };
template<class T> using TLayers = std::array<T, static_cast<unsigned>(ELayer::Count)>;
using FImages = TLayers<FRDGTextureHandle>;
[[nodiscard]] inline TLayers<FRHITextureDesc> Describe(std::uint32_t Edge, std::uint32_t Sky) noexcept
{
    using U = ERHITextureUsage;
    using F = ERHIFormat;
    constexpr auto Upload = U::TransferDst | U::Sampled;
    constexpr auto Cache = U::Storage | U::TransferSrc | U::Sampled;
    return {{
        {Edge,Edge,1,F::R8G8B8A8_UNorm,Upload,"SurfaceCache.Albedo"},
        {Edge,Edge,1,F::R8G8B8A8_UNorm,Upload,"SurfaceCache.Normal"},
        {Edge,Edge,1,F::R8G8B8A8_UNorm,Upload,"SurfaceCache.Emissive"},
        {Edge,Edge,1,F::R16_SFloat,Upload,"SurfaceCache.Depth"},
        {Edge,Edge,1,F::R16G16B16A16_SFloat,Cache,"SurfaceCache.Radiance"},
        {Edge,Edge,1,F::R8_UNorm,Cache,"SurfaceCache.Frames"},
        {Edge,Edge,1,F::R16G16_SFloat,Cache,"SurfaceCache.Moments"},
        {Sky,Sky,static_cast<std::uint32_t>(std::bit_width(Sky)),F::R16G16B16A16_SFloat,Upload,
            "SurfaceCache.Sky",1,6,ERHITextureDimension::TextureCube}
    }};
}

struct FAtlas
{
    TLayers<FRHITextureHandle> Textures{};
    TLayers<FRHITextureDesc> Descs{};
};

enum class EUpdate { Upload, Relight, ReadOnly, Deferred };
struct FRequest
{
    // A new bake uses a new immutable object. Resident history retains these
    // snapshots until replacement, Reset or destruction. Never mutate aliases.
    std::shared_ptr<const FCapture> Capture;
    std::shared_ptr<const FSky> Sky;
    const FAtlas* Resident{};
    FShaderFloat3 ToSun{0,0,1}, SunRadiance{}, Eye{};
    float SkyScale = 1;
    std::span<const FLight> Lights;
    // Limit in cards, combined with the current Feature's graph allowance.
    // Initialization and overdue cards are mandatory and report any overrun.
    // The default forbids stale radiance. Opt in explicitly to defer lighting
    // edits by at most this many accepted updates of this atlas.
    std::uint32_t CardBudget = UINT32_MAX;
    std::uint32_t MaxDeferredUpdates{};
    std::span<const FFeedback> Feedback;
    std::shared_ptr<const FCapture> FeedbackSource; // reject expired card IDs
    float Blend = 1;        // minimum temporal weight of new radiance
    float Bounce = 0;       // previous radiance, disabled on first upload
    float BounceDistance = .1f;
    float DepthTolerance = .1f;
    FRDGTextureHandle SunDepth{}; // optional sampled reverse-Z projected shadow map
    FShaderMatrix4 WorldToShadowUv{};
    float ShadowBias = .0005f;
    // Stable content version in this cache. A live map with no version must
    // be treated as changed on every update, regardless of its graph handle.
    std::uint64_t SunDepthRevision{};
};
struct FOutput
{
    FBinding Binding{};
    FImages Images{};
    EUpdate Update{};
    std::uint32_t RelitCards{}, RelitTiles{};
    std::uint32_t InvalidatedCards{}, OverBudgetCards{};
    std::uint32_t FirstUpdated = UINT32_MAX;
    bool HistoryReset{};
    std::uint64_t TextureUploadBytes{}, HistoryCopyBytes{};
};

// Build and BakeSky require no device and may run concurrently on independent
// outputs. Other calls run serially on the graphics driver. Input spans are
// borrowed for Record only. CPU failures leave their outputs untouched. A rejected
// Record invalidates this declaration: abort the graph. Allocation failures may
// throw. The compiled code must outlive graph recording.
class ISurfaceCache
{
public:
    virtual ~ISurfaceCache() = default;
    [[nodiscard]] virtual bool Build(std::span<const FMesh> Meshes, std::uint32_t AtlasEdge,
                                     FCapture& Out, std::string& Error) const = 0;
    [[nodiscard]] virtual bool BakeSky(const FSkyDome& Dome, std::uint32_t FaceEdge, FSky& Out) const = 0;
    [[nodiscard]] virtual bool Initialize(const FRenderContext& Ctx, std::string& Error) = 0;
    [[nodiscard]] virtual bool Record(const FRenderFrameContext& Ctx, const FRequest& Request, FOutput& Out) = 0;
    // Observe each resident execution before the next declaration. Pass {}
    // on abort. The provider never waits. Share one binding for readers of
    // the same atlas in a graph. Pending submissions are not cache hits.
    [[nodiscard]] virtual bool Observe(const FRDGExecution& Execution) noexcept = 0;
    // Reset on empty contributors, external atlas replacement or device loss.
    // Release any retained submission before releasing the RDG service.
    virtual void Reset() noexcept = 0;
};

// Link the default factory, or supply an implementation of ISurfaceCache.
[[nodiscard]] std::unique_ptr<ISurfaceCache> CreateSurfaceCache();
} // namespace Maho::SurfaceCache
