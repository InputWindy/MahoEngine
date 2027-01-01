// Copyright (c) 2026 Maho Engine contributors.
// Production component backend, material programs, RDG culling, indirect draws
// and device readback. Only the downstream count probe is test-specific.
#include <MaterialResolveRenderFeature/VisibilityBuffer.h>
#include <Core/Module/ServiceRegistry.h>
#include <EntryPoint.h>
#include <RHI/TextureLayout.h>
#include <Material/VertexFactories/SurfaceBake.h>
#include <Material/VertexFactories/Varyings.h>
#include <Material/SurfaceCompiler.h>
#include <NanoMesh/NanoMeshCodec.h>
#include <NanoMesh/NanoMeshHierarchy.h>
#include <StreamingCore/Readback.h>
#include <VirtualShadowMap/VirtualShadowMap.h>
#include <SurfaceCache/SurfaceCache.h>
#include <GPUDriven/VirtualStreaming.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <GPUDriven/GeometryRenderFeature.h>
#include <GPUDriven/InstanceData.h>
#include <GPUDriven/ComputeVertexFactory.h>
#include <GPUDriven/Landscape.h>
#include <GPUDriven/ShadowCasters.h>
#include <GPUDriven/CascadeCasters.h>
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>
#include <LightingRenderFeature/LightingRenderFeature.h>
#include <TranslucencyRenderFeature/TranslucencyRenderFeature.h>
#include <ShadowRenderFeature/CSM.h>
#include <ShadowRenderFeature/VSM.h>
#include <OutputRenderFeature/OutputRenderFeature.h>
#include <SpriteRenderFeature/SpriteRenderFeature.h>
#include <UIRenderFeature/UIRenderFeature.h>
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include "RenderTestPolicies.h"
#include <RenderScene/IRenderScene.h>
#include <Runtime/EngineBase.h>
#include "GPUDrivenRefitWorkloads.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

void TestGPUDrivenAdmission(Maho::IRHI& Device);
void CheckShadowVertices();

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using namespace Maho::GPUDriven;
namespace Sh = Maho::Shadow;
using VirtualShadow::FShadowProjection;
using VirtualShadow::FVirtualShadows;
using FCSMPolicy = Sh::TCSMTraits<>;
using FShadowPipeline = Sh::TShadowPipeline<FCSMPolicy::FSamplingPolicy, Sh::FVSMTraits::FSamplingPolicy>;
using FGeometry = TGeometryRenderFeature<TGeometryTraits<Translucency::FAlphaTraits>>;
using FAlphaFeature = Translucency::TRenderFeature<Translucency::FAlphaTraits>;
using FSelectionFeature = TVisibilityRenderFeature<TVisibilityTraits<true, true, true>>;
using FRasterFeature = TMaterialResolveRenderFeature<FGeometry, FSelectionFeature>;
using FHZBFeature = HZB::THZBRenderFeature<HZB::FComputeTraits>;
using FRetestFeature = TGraphRenderFeature<FRetestTraits>;
using FGI = TIndirectTraits<true>;
using FLightPaths = TLightCullingTraits<true, true>;
template<class S> using TLightResolve = TDeferredLightingTraits<FLightPaths, S, FGI>;
using FLightingFeature = TLightingRenderFeature<TLightResolve<FShadowPipeline>>;
using FCascadesOnly = Sh::TShadowPipeline<FCSMPolicy::FSamplingPolicy>;

// These are project choices, both expressed entirely at compile time.
// The host compares the resolved device with the whole candidate once.
using FVirtualOnly = Sh::TShadowPipeline<Sh::FVSMSampling>;
constexpr auto VirtualPath = CombineRenderRequirements(Sh::FVSMTraits::Requirements,
    TLightResolve<FVirtualOnly>::Requirements);
constexpr auto CascadePath = CombineRenderRequirements(FCSMPolicy::Requirements,
    TLightResolve<FCascadesOnly>::Requirements);
static_assert(VirtualPath.MultiDrawIndirect && VirtualPath.Bindless && VirtualPath.MinVertexClipDistances == 4);
static_assert(!CascadePath.MultiDrawIndirect && !CascadePath.Bindless && CascadePath.MinUniformBufferRange == GPUDriven::LightingShaders::LightingRows * sizeof(FShaderFloat4));
static_assert(CascadePath.MinTextureDimension2D == 2048 && VirtualPath.DepthFormat == ERHIFormat::D32_SFloat);
static_assert(TLightResolve<FShadowPipeline>::ResolveVariantCount == 27);
static_assert(FCascadesOnly::Supports<FCSMPolicy> && !FCascadesOnly::Supports<Sh::FVSMTraits>);

template<class Pipeline, class Sampling>
concept CCanSample = requires(const typename Pipeline::FSampling& Packet) { Packet.template Get<Sampling>(); };
static_assert(CCanSample<FShadowPipeline, Sh::FCSMSampling> && CCanSample<FShadowPipeline, Sh::FVSMSampling>);
static_assert(CCanSample<FCascadesOnly, Sh::FCSMSampling> && !CCanSample<FCascadesOnly, Sh::FVSMSampling>);
static_assert(std::is_same_v<Sh::FVSMTraits::FSamplingPolicy, Sh::FPrebuiltVSMTraits::FSamplingPolicy>);
static_assert(std::is_same_v<Sh::FVSMTraits::FSamplingPolicy, Sh::FUntexturedVSMTraits::FSamplingPolicy>);

#define EXPECT(Expr) do { if (!(Expr)) { \
    std::fprintf(stderr, "GPUDriven failed at line %d: %s\n", __LINE__, #Expr); \
    throw std::runtime_error(#Expr); } } while (false)

struct FPolicy : RenderTests::FOfflineDriven
{
    static constexpr bool bRequireBindless = true;
    static constexpr bool bRequireMultiDrawIndirect = true;
    static constexpr bool bHasInlineFrameHooks = true;
    static void OnBeforeRecordInline(FRenderFrameContext& Ctx)
    {
        if (!Ctx.Blackboard || !Ctx.UserFrameData) return Ctx.RequestAbort();
        Ctx.Blackboard->Emplace<FView>(*static_cast<const FView*>(Ctx.UserFrameData));
        Ctx.UserFrameData = nullptr;
    }
};
using FRenderer = TRenderFramework<FPolicy>;
using FDirect = TGeometryRenderFeature<TGeometryTraits<void, false>>;
using FFlat = TVisibilityRenderFeature<TVisibilityTraits<false, false, false>>;
using FPlainRaster = TMaterialResolveRenderFeature<FDirect, FFlat>;
using FDirectHistory = TMaterialResolveRenderFeature<FDirect, FSelectionFeature>;
using FResolveOnly = TMaterialResolveRenderFeature<FGeometry, FFlat>;
static_assert(FRenderer::SupportsPipeline<FDirect, FFlat, FPlainRaster>());
static_assert(FRenderer::SupportsPipeline<FDirect, FSelectionFeature, FDirectHistory, FHZBFeature, FRetestFeature>());
static_assert(FRenderer::SupportsPipeline<FGeometry, FFlat, FResolveOnly, FAlphaFeature>());
// Reusing a raster stage with just one mismatched producer must fail.
static_assert(!FRenderer::SupportsPipeline<FGeometry, FFlat, FPlainRaster, FAlphaFeature>());
static_assert(!FRenderer::SupportsPipeline<FDirect, FSelectionFeature, FPlainRaster>());
static_assert(!FRenderer::SupportsPipeline<FDirect, FFlat, FPlainRaster, FHZBFeature, FRetestFeature>());
static_assert(!FRenderer::SupportsPipeline<FGeometry, FSelectionFeature, FRasterFeature, FAlphaFeature>());
static_assert(!FRenderer::SupportsPipeline<FGeometry, FSelectionFeature, FRasterFeature, FHZBFeature, FAlphaFeature>());
static_assert(!FRenderer::SupportsPipeline<FGeometry, FSelectionFeature, FRasterFeature, FRetestFeature, FAlphaFeature>());
static_assert(!FRenderer::SupportsPipeline<FGeometry, FSelectionFeature, FRasterFeature, FHZBFeature, FRetestFeature>());
static_assert(FRenderer::SupportsPipeline<FGeometry, FSelectionFeature, FRasterFeature, FHZBFeature, FRetestFeature, FAlphaFeature>());
using FBothLights = TLightCullingRenderFeature<FLightPaths>;
static_assert(FRenderer::SupportsPipeline<TGIRenderFeature<FGI>>());
static_assert(FRenderer::SupportsPipeline<FDirect, FFlat, FPlainRaster, FBothLights>());
static_assert(!FRenderer::SupportsPipeline<FDirect, FFlat, FPlainRaster, FBothLights, FLightingFeature>());
static_assert(!FRenderer::SupportsPipeline<FDirect, FFlat, FPlainRaster,
    TGIRenderFeature<TIndirectTraits<false>>, FBothLights, FLightingFeature>());
static_assert(!FRenderer::SupportsPipeline<TGIRenderFeature<FGI>, FBothLights, FLightingFeature>());
static_assert(!FRenderer::SupportsPipeline<FDirect, FFlat, FPlainRaster, TGIRenderFeature<FGI>, FBothLights, FLightingFeature,
    FCascadesOnly::TProducer<FCSMPolicy>>());
static_assert(FRenderer::SupportsPipeline<FDirect, FFlat, FPlainRaster, TGIRenderFeature<FGI>, FBothLights, FLightingFeature,
    FShadowPipeline::TProducer<FCSMPolicy>, FShadowPipeline::TProducer<Sh::FVSMTraits>>());
using FPixel = std::array<std::uint8_t, 4>;
constexpr unsigned Side = 128;
constexpr FAssetGuid Mesh{1, 1}, Skinned{1, 2}, Skeleton{1, 3}, Pose{1, 4}, Height{1, 5}, InstanceStreamId{1, 6};
constexpr FAssetGuid Left{2, 1}, Right{2, 2}, Override{2, 3}, Coarse{2, 4}, Ground{2, 5};
constexpr std::array Materials{Left, Right, Override, Coarse, Ground};
constexpr FPixel Red{255, 0, 0, 255}, Green{0, 255, 0, 255}, Blue{0, 0, 255, 255};
constexpr FPixel Yellow{255, 255, 0, 255}, Cyan{0, 255, 255, 255}, Clear{};
constexpr std::array GridColors{Red, Green, Blue, Yellow};
enum ELayer : std::uint32_t
{
    Skin = 1, Spline = 2, Landscape = 4, Static = 8, Dynamic = 16, Instances = 32, Foliage = 64, Cluster = 128
};

struct FTestSceneStream
{
    TServiceLease<IRenderSceneService> Service = GetService<IRenderSceneService>();
    IRenderScene* Scene = Service ? Service->CreateScene(ESpaceDimType::Space3D) : nullptr;
    ~FTestSceneStream() { if (Scene) Service->DestroyScene(Scene); }
    FRenderSceneSnapshot Publish(std::span<const FRenderProxy> Proxies) const
    {
        EXPECT(Scene && Scene->Apply({{}, Proxies, {}}));
        auto Snapshot = Scene->Snapshot();
        EXPECT(Snapshot && Snapshot->Size() == Proxies.size());
        return Snapshot;
    }
};

FRenderSceneSnapshot Publish(std::span<const FRenderProxy> Proxies)
{
    return FTestSceneStream{}.Publish(Proxies);
}

// The fine mesh has one quad per slot. Coarse geometry uses the third
// material on a single quad, so a stale section or LOD changes the image.
template<class T>
T MakeMesh(bool Fine)
{
    T Data;
    const auto Quad = [&](float X0, float X1)
    {
        const auto First = static_cast<std::uint32_t>(Data.Vertices.size());
        for (const FVec2 P : {FVec2{X0, -.4f}, FVec2{X1, -.4f}, FVec2{X1, .4f}, FVec2{X0, .4f}})
        {
            auto& V = Data.Vertices.emplace_back();
            V.Position[0] = P.X;
            V.Position[1] = P.Y;
            V.Normal[1] = 0;
            V.Normal[2] = 1;
        }
        for (const auto I : {0u, 1u, 2u, 0u, 2u, 3u}) Data.Indices.push_back(First + I);
    };
    if (Fine) { Quad(-.36f, 0); Quad(0, .36f); }
    else Quad(-.36f, .36f);
    return Data;
}

constexpr unsigned Columns = Side / 2;
constexpr unsigned GridSize = Side * Columns;

// A fine quad occupies two by one pixels, with one pixel for each material.
// Mirror the Y pattern so either viewport origin yields the same RGBA bytes.
unsigned Pattern(unsigned Column, unsigned Row)
{
    return Column ^ std::min(Row, Side - 1 - Row);
}

enum class EScene { Fixed, All, Grid, Pair };

std::shared_ptr<const FScene> BuildScene(EScene Set, bool Motion = false, std::span<const float> Displacements = {},
    bool SplitUses = false, const FTestSceneStream* Stream = nullptr, float StaticX = 0.f)
{
    FMeshAssetMeta Meta;
    Meta.BoundsMin[0] = -.36f;
    Meta.BoundsMax[0] = .36f;
    Meta.BoundsMin[1] = -.4f;
    Meta.BoundsMax[1] = .4f;
    Meta.BoundingRadius = .54f;
    Meta.MaterialSlots = {{"Left", Left}, {"Right", Right}, {"Far", Coarse}};
    Meta.Lods = {
        {0, 8, 12, 0, 1.f, {{0, 6, 0}, {6, 6, 1}}},
        {1, 4, 6, 0, .25f, {{0, 6, 2}}}
    };
    const auto Backend = CreateBackend();
    EXPECT(Backend);
    std::string Error;
    std::array RigidData{MakeMesh<FStaticMeshLodPayload>(true), MakeMesh<FStaticMeshLodPayload>(false)};
    if (!Displacements.empty())
        for (auto& V : RigidData[0].Vertices)
            V.UV0[0] = V.Position[0] == 0 ? -1.f : 1.f;
    if (Motion)
    {
        // Displace both sides of the silhouette before quantization. Direct,
        // pulled and caster geometry consume the same frozen asset revision.
        auto Cooked = BakeSurfaceVertices<FStaticMeshLodPayload>(Meta,RigidData,
            [](unsigned, unsigned Slot, auto& Vertex)
            {
                Vertex.Position[0] += Slot==0 ? -.125f : .125f;
                return true;
            });
        EXPECT(Cooked && Cooked->Meta.BoundsMin[0] < -.48f && Cooked->Meta.BoundsMax[0] > .48f);
        Meta = Cooked->Meta;
        std::ranges::move(Cooked->Levels,RigidData.begin());
    }
    if (Set == EScene::Grid)
    {
        Meta.Lods[1].ScreenSizeHint = .01f;
        std::vector<FMeshInstance> Cells(GridSize);
        for (unsigned I = 0; I < GridSize; ++I)
        {
            auto& Item = Cells[I];
            if (SplitUses)
            {
                const unsigned Flags = I % 64;
                Item.Intent.Mask=FRenderIntent::AllFlags;
                Item.Intent.Flags=Flags;
            }
            const auto X = I % Columns, Y = I / Columns;
            Item.LocalTransform.Position = {(2. * X + 1.) / Columns - 1., (2. * Y + 1.) / Side - 1., .5};
            Item.LocalTransform.Scale = {.035f, .015f, 1};
            const auto Bits = Pattern(X, Y);
            if (Bits & 1u) EXPECT(Item.OverrideMaterials.SetMaterial(0, Override));
            if (Bits & 2u) EXPECT(Item.OverrideMaterials.SetMaterial(1, Coarse));
        }
        const FMeshInstanceStreamView StreamView{InstanceStreamId, 4, Cells};
        FInstancedStaticMeshProxy Grid{};
        Grid.Mesh = Mesh;
        Grid.Instances = {InstanceStreamId, 0, GridSize, StreamView.Revision};
        FRenderProxy Proxy{};
        Proxy.Object = 1;
        Proxy.Payload = Grid;
        Proxy.VisibilityMask = Instances;
        Proxy.RelativeWorldAabb = {{-1, -1, .5f}, {1, 1, .5f}};
        const FMeshSource Source{Mesh, 0, &Meta, RigidData, {}};
        auto Scene = Backend->Build({Publish({&Proxy, 1}), {&Source, 1}, {&StreamView, 1}, {}, {}, Materials}, Error);
        if (!Scene) std::fprintf(stderr, "GPUDriven grid build failed: %s\n", Error.c_str());
        EXPECT(Scene && Scene->Batches.size() == 1 && Scene->Objects.size() == GridSize);
        EXPECT(Scene->Candidates.size() == GridSize * 3);
        return Scene;
    }
    auto SkinMeta = Meta;
    SkinMeta.bIsSkinned = true;
    SkinMeta.SkeletonGuid = Skeleton;
    const std::array SkinData{MakeMesh<FSkinnedMeshLodPayload>(true), MakeMesh<FSkinnedMeshLodPayload>(false)};
    const std::array Sources{
        FMeshSource{Skinned, 0, &SkinMeta, {}, SkinData},
        FMeshSource{Mesh, 0, &Meta, RigidData, {}},
        FMeshSource{Mesh, 17, &Meta, RigidData, {}}
    };

    std::vector<FRenderProxy> Proxies;
    const auto Add = [&](FRenderProxyPayload Payload, ELayer Layer, float X = 0.f) -> FRenderProxy&
    {
        auto& P = Proxies.emplace_back();
        P.Object = Proxies.size();
        P.Payload = std::move(Payload);
        P.RelativePosition = {0, 0, .5f};
        P.RelativeWorldAabb = {{X - .36f, -.4f, .5f}, {X + .36f, .4f, .5f}};
        if (Motion)
        {
            P.RelativeWorldAabb = {{-2.f,-2.f,-2.f},{2.f,2.f,2.f}};
        }
        P.VisibilityMask = Layer;
        return P;
    };
    // Neither object is translated along X. Only the two different vertex
    // deformations can move the source mesh to opposite halves of the view.
    auto Bone = FVertexObjectData::Identity;
    Bone[12] = -.48f;
    const FPoseSource Palette{Pose, 9, Skeleton, {&Bone, 1}};
    FSkeletalMeshProxy Actor{};
    Actor.Mesh = Skinned;
    Actor.Pose = Pose;
    Actor.PoseRevision = Palette.Revision;
    EXPECT(Actor.OverrideMaterials.SetMaterial(1, Override));
    Add(Actor, Skin, -.48f);
    if (Set == EScene::Pair)
    {
        // Same PSO, different object, pose and material. Both draws must
        // refresh their per-object bindings inside the single rendering scope.
        Actor.PoseRevision = 10;
        Actor.OverrideMaterials = {};
        EXPECT(Actor.OverrideMaterials.SetMaterial(0, Coarse));
        Add(Actor, Skin, .48f).RelativePosition.X = .20f;
        auto Other = FVertexObjectData::Identity;
        Other[12] = .28f;
        const std::array Poses{Palette, FPoseSource{Pose, 10, Skeleton, {&Other, 1}}};
        auto Pair = Backend->Build({Publish(Proxies), Sources, {}, Poses, {}, Materials}, Error);
        EXPECT(Pair && Pair->Batches.size() == 2);
        return Pair;
    }
    FSplineMeshProxy Road{};
    Road.Mesh = Mesh;
    Road.Segment.Start = {.12f, 0, 0};
    Road.Segment.End = {.84f, 0, 0};
    Road.Segment.StartTangent = Road.Segment.EndTangent = {.72f, 0, 0};
    EXPECT(Road.OverrideMaterials.SetMaterial(0, Override));
    Add(Road, Spline, .48f);

    const FHeightSource Tile{Height, 2, 2, 0, 0, {1.8f, 1.4f}, 1, 0, {}};
    auto& Terrain = Add(FLandscapeProxy{Height, Ground, {}, 1, 1}, Landscape);
    Terrain.RelativePosition = {-.9f, -.7f, 0};
    Terrain.RelativeWorldAabb = {{-.9f, -.7f, 0}, {.9f, .7f, 1}};

    std::array<FMeshInstance, 3> Items{};
    const FMeshInstanceStreamView StreamView{InstanceStreamId, 3, Items};
    const bool IncludeRigid = Set == EScene::All;
    if (IncludeRigid)
    {
        Add(FStaticMeshProxy{Mesh}, Static).RelativePosition.X = StaticX;
        FDynamicMeshProxy Runtime{};
        Runtime.Mesh = Mesh;
        Runtime.GeometryRevision = 17;
        EXPECT(Runtime.OverrideMaterials.SetMaterial(0, Override));
        Add(Runtime, Dynamic);

        // Item zero is deliberately outside the declared range. Item one
        // inherits the batch override. Item two replaces that same slot.
        Items[1].LocalTransform.Position.X = -.48;
        Items[2].LocalTransform.Position.X = .48;
        if (SplitUses)
        {
            using E = ERenderParticipation;
            Items[1].Intent.Set(E::ContributeGI,false);
            Items[2].Intent.Set(E::MainView,true);
            Items[2].Intent.Set(E::Capture,false);
            Items[2].VisibilityMask=Instances;
        }
        else EXPECT(Items[2].OverrideMaterials.SetMaterial(1, Left));
        const auto Group = [&](auto Proxy, ELayer Layer)
        {
            Proxy.Mesh = Mesh;
            Proxy.Instances = {InstanceStreamId, 1, 2, StreamView.Revision};
            EXPECT(Proxy.OverrideMaterials.SetMaterial(1, Override));
            if (Layer == Foliage) EXPECT(Proxy.OverrideMaterials.SetMaterial(0, Right));
            auto& Entry=Add(Proxy, Layer);
            Entry.RelativeWorldAabb = {{-.84f, -.4f, .5f}, {.84f, .4f, .5f}};
            if (SplitUses) Entry.Intent.Set(ERenderParticipation::MainView,false);
        };
        Group(FInstancedStaticMeshProxy{}, Instances);
        Group(FFoliageProxy{}, Foliage);
        FHLODProxy Merged{};
        Merged.Mesh = Mesh;
        Merged.Cluster = 1;
        Merged.Lod.Min = 1;
        Add(Merged, Cluster);
    }
    FSceneInput Input{Stream ? Stream->Publish(Proxies) : Publish(Proxies),
        Sources, {&StreamView, 1}, {&Palette, 1}, {&Tile, 1}, Materials};
    Input.MaterialDisplacements=Displacements;
    if (SplitUses)
    {
        const auto Saved=Items[1].Intent;
        Items[1].Intent.Mask |= 0x80000000u;
        EXPECT(!Backend->Build(Input, Error));
        Items[1].Intent=Saved;
    }
    auto Scene = Backend->Build(Input, Error);
    if (!Scene) std::fprintf(stderr, "GPUDriven scene build failed: %s\n", Error.c_str());
    EXPECT(Scene && Scene->Batches.size() == (IncludeRigid ? 4u : 3u));
    return Scene;
}

// A blank image alone cannot distinguish GPU culling from raster clipping.
// Observe the actual per-batch counter via a later pass on the graphics queue.
// No host read or wait enters the production feature.
using FCounts = std::array<std::uint32_t, 4>; // Rigid, Skin, Spline, Landscape.
class FCountProbe final : public IRenderFeature, public FSceneUploadStats
{
    FRHIBufferDesc Desc{2 * sizeof(FCounts) + Side*Side*8, ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "Test.Counts"};
    FRHIBufferHandle Buffer{};
public:
    enum class EReject { None, BeforeExecute, AfterUpload, Recording };
    EReject Reject = EReject::None;
    bool DidReject = false;
    bool ExpectMotion = false, FullMotion = false, CaptureMotion = false;
    bool HasLate = false;
    bool HasVisibility = false;
    FCounts Late{};
    std::string_view GetName() const noexcept override { return "GPUDriven.TestCounts"; }
    std::int32_t GetOrder() const noexcept override { return 601; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        Buffer = Ctx.RHI->CreateBuffer(Desc);
        return Buffer.IsValid();
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Out = Ctx.Blackboard->Find<FOutput>();
        if (!Out || !Out->BatchCount || Out->BatchCount > FCounts{}.size()) return Ctx.RequestAbort();
        static_cast<FSceneUploadStats&>(*this) = Out->Uploads;
        HasVisibility = Out->Visibility.Ids.IsValid();
        if (Reject == EReject::BeforeExecute)
        {
            DidReject = true;
            return Ctx.RequestAbort();
        }
        if (Reject == EReject::AfterUpload)
        {
            if (!Ctx.Builder.OnSlotReady([this] { DidReject = true; return false; })) Ctx.RequestAbort();
            return;
        }
        if (Reject == EReject::Recording)
        {
            if (!Ctx.Builder.AddPass("Test.CancelGeometry",[](IRDGPassBuilder&) -> FRDGExecuteFn
            {
                return [](const FRDGPassContext&) { throw std::runtime_error("geometry recording fault"); };
            }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
            return;
        }
        const auto Src = Out->Counts, Second = Out->LateCounts;
        HasLate = Second.IsValid();
        const auto Dst = Ctx.Builder.ImportExternalBuffer("Test.Counts", Buffer, Desc, ERHIBufferState::TransferDst);
        const auto Bytes = Out->BatchCount * sizeof(std::uint32_t);
        const auto* Images = Ctx.Blackboard->Find<FRenderViews>();
        if (!Images || !Images->Main.SceneDepth.Texture.IsValid()) return Ctx.RequestAbort();
        if (Images->Main.Velocity.Texture.IsValid() != ExpectMotion) return Ctx.RequestAbort();
        if (const auto Motion = Images->Main.Velocity.Texture; Motion.IsValid() && !CaptureMotion)
        {
            const bool Full = FullMotion;
            if (!std::ranges::all_of(Images->Captures, [](const auto& V){return V.bDepthOnly;})) return Ctx.RequestAbort();
            if (!Ctx.Builder.AddPass("Test.Motion", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
            {
                if (!P.ReadTexture(Motion, ERHITextureState::TransferSrc)
                    || !P.WriteBuffer(Dst, ERHIBufferState::TransferDst)) return {};
                return [=](const FRDGPassContext& C)
                {
                    FRHITextureCopyRegion Region{};
                    if (!Full) Region.TextureOffset = {int(.41f * Side), Side / 2, 0};
                    Region.Extent = {Full ? Side : 1u,Full ? Side : 1u,1};
                    C.CommandList.CopyTextureToBuffer(C.GetRHITexture(Motion), C.GetRHIBuffer(Dst),
                        Region, 2 * sizeof(FCounts));
                };
            }, ERDGPassFlags::NeverCull)) return Ctx.RequestAbort();
        }
        const auto& Captures = Images->Captures;
        if (!std::ranges::all_of(Captures, [](const auto& V) { return V.bDepthOnly && V.SceneDepth.Texture.IsValid(); }))
        {
            if (Captures.size() != 2) return Ctx.RequestAbort();
            const bool Velocity = CaptureMotion;
            const std::array Targets{
                Velocity ? Captures[0].Velocity.Texture : Captures[0].SceneColor.Texture,
                Velocity ? Captures[1].Velocity.Texture : Captures[1].SceneColor.Texture};
            for (const auto Target : Targets)
            {
                const auto CaptureDesc = Ctx.Builder.GetTextureDesc(Target);
                if (!CaptureDesc || CaptureDesc->Format != ERHIFormat::R16G16B16A16_SFloat) return Ctx.RequestAbort();
            }
            if (Targets[0] == Targets[1] || Targets[0] == Images->Main.SceneColor.Texture
                || Targets[1] == Images->Main.SceneColor.Texture)
                return Ctx.RequestAbort();
            if (!Ctx.Builder.AddPass("Test.Captures", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
            {
                if (!P.ReadTexture(Targets[0], ERHITextureState::TransferSrc)
                    || !P.ReadTexture(Targets[1], ERHITextureState::TransferSrc)
                    || !P.WriteBuffer(Dst, ERHIBufferState::TransferDst)) return {};
                return [=](const FRDGPassContext& C)
                {
                    FRHITextureCopyRegion Region{};
                    Region.TextureOffset = {Velocity ? int(Side/2+20) : int(.59f * Side), Side / 2, 0};
                    Region.Extent = {1,1,1};
                    for (unsigned I = 0; I < 2; ++I)
                        C.CommandList.CopyTextureToBuffer(C.GetRHITexture(Targets[I]), C.GetRHIBuffer(Dst),
                            Region, 2 * sizeof(FCounts) + I * 8);
                };
            }, ERDGPassFlags::NeverCull)) return Ctx.RequestAbort();
        }
        if (!Ctx.Builder.AddPass("Test.CopyCounts", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if ((Second.IsValid() && !Pass.ReadBuffer(Second, ERHIBufferState::TransferSrc))
                || !Pass.ReadBuffer(Src, ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Dst, ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Src), C.GetRHIBuffer(Dst), Bytes);
                if (Second.IsValid()) C.CommandList.CopyBuffer(C.GetRHIBuffer(Second),
                    C.GetRHIBuffer(Dst), Bytes, 0, sizeof(FCounts));
            };
        }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }

    using FHalfPixel = std::array<std::uint16_t,4>;
    std::vector<FHalfPixel> ReadVelocity(IRHI& Device) const
    {
        std::vector<FHalfPixel> Values(Side*Side);
        EXPECT(FullMotion && Device.ReadbackBuffer(Buffer,std::as_writable_bytes(std::span(Values)),2*sizeof(FCounts)));
        return Values;
    }
    std::array<FHalfPixel,2> ReadCaptures(IRHI& Device) const
    {
        std::array<FHalfPixel,2> Results{};
        EXPECT(Device.ReadbackBuffer(Buffer, std::as_writable_bytes(std::span(Results)), 2 * sizeof(FCounts)));
        return Results;
    }

    void CheckCaptures(IRHI& Device) const
    {
        const auto Results = ReadCaptures(Device);
        EXPECT((Results[0] == FHalfPixel{0,0x3c00,0,0x3c00} && Results[1] == FHalfPixel{}));
    }

    void Check(IRHI& Device, const FScene& Scene, FCounts Expected)
    {
        std::array<FCounts, 2> Read{};
        EXPECT(Device.ReadbackBuffer(Buffer, std::as_writable_bytes(std::span(Read))));
        const auto& Actual = Read.front();
        Late = HasLate ? Read.back() : FCounts{};
        for (std::size_t I = 0; I < Scene.Batches.size(); ++I)
        {
            const auto Geometry = static_cast<unsigned>(Scene.Batches[I].Geometry);
            if (Actual[I] != Expected[Geometry])
                std::fprintf(stderr, "Batch %zu geometry %u draws %u expected %u\n", I, Geometry, Actual[I], Expected[Geometry]);
            EXPECT(Actual[I] == Expected[Geometry]);
            Expected[Geometry] = 0;
        }
        EXPECT(Expected == FCounts{});
    }

    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        Ctx.RHI->DestroyBuffer(Buffer);
        Buffer = {};
    }
    void OnDeviceFault() noexcept override { Buffer = {}; }
};

// Keep the image owners outside the feature and release only after a drain,
// including during exception unwinding. Renderer and features outlive this guard.
struct FAssets
{
    IRHI& Device;
    FRenderer& Renderer;
    FHeightTexture HeightImage{Height};
    FSurfaceImage Albedo{}, Lattice{};
    FGeometryBackend* Attached = nullptr;
    FCountProbe* Probe = nullptr;

    ~FAssets() noexcept
    {
        if (!Release()) std::fprintf(stderr, "GPUDriven assets retained for device teardown\n");
    }

    void Upload()
    {
        const auto Image = [&](auto& Dest, const std::array<FPixel, 4>& Pixels, std::string_view Name)
        {
            Dest.Desc = {2, 2, 1, ERHIFormat::R8G8B8A8_UNorm, ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst, Name};
            Dest.Texture = Device.CreateTexture(Dest.Desc);
            EXPECT(Dest.Texture.IsValid());
            EXPECT(Device.UploadTextureBlocking(Dest.Texture, std::as_bytes(std::span(Pixels))));
        };
        // The gradient crosses the two deformed meshes at reverse depth .5.
        constexpr FPixel Low{64, 0, 0, 255}, High{192, 0, 0, 255};
        Image(HeightImage, {Low, High, Low, High}, "Test.Height");
        Image(Albedo, {Cyan, Cyan, Cyan, Cyan}, "Test.Albedo");
        Albedo.BindlessIndex = Device.RegisterBindlessTexture(Albedo.Texture);
        EXPECT(Albedo.BindlessIndex != KInvalidBindlessIndex);
    }

    void Attach(FGeometryBackend& Feature, FCountProbe& Counts)
    {
        EXPECT(!Attached && !Probe);
        if (!Renderer.AttachExternalFeature(&Feature))
        {
            const auto Error = Feature.GetAttachError();
            std::fprintf(stderr, "GPUDriven attach failed: %.*s\n", int(Error.size()), Error.data());
            throw std::runtime_error("GPUDriven attach failed");
        }
        Attached = &Feature;
        EXPECT(Renderer.AttachExternalFeature(&Counts));
        Probe = &Counts;
    }

    bool Release() noexcept
    {
        if (Probe && !Renderer.DetachExternalFeature(Probe)) return false;
        Probe = nullptr;
        if (Attached && !Renderer.DetachExternalFeature(Attached)) return false;
        Attached = nullptr;
        if (!Albedo.Texture.IsValid() && !HeightImage.Texture.IsValid() && !Lattice.Texture.IsValid()) return true;
        if (!Device.IsInitialized() || Device.GetDeviceFault() != ERHIDeviceFault::None) return false;
        try
        {
            if (Albedo.BindlessIndex != KInvalidBindlessIndex)
            {
                Device.UnregisterBindlessTexture(Albedo.BindlessIndex);
                Albedo.BindlessIndex = KInvalidBindlessIndex;
            }
            if (Albedo.Texture.IsValid()) Device.DestroyTexture(Albedo.Texture);
            Albedo.Texture = {};
            if (HeightImage.Texture.IsValid()) Device.DestroyTexture(HeightImage.Texture);
            HeightImage.Texture = {};
            if (Lattice.Texture.IsValid()) Device.DestroyTexture(Lattice.Texture);
            Lattice.Texture = {};
            return true;
        }
        catch (...) { return false; }
    }
};

static_assert(std::is_same_v<Sh::TShadowRequests<Sh::FPrebuiltVSMTraits>::FRequest,
                             VirtualShadow::FVirtualShadows>);

// Count callbacks independently of the actual page provider. Rejection must
// happen in framework preflight, before any producer initialization.
struct FVSMProbe final : TRenderFeatureBase<Sh::FVSMTraits>
{
    bool Attached = false;
    bool OnAttach(const FRenderContext&) override { Attached = true; return false; }
    void OnRecord(const FRenderFrameContext& Ctx) override { Ctx.RequestAbort(); }
};

void CheckVirtualShadowRequirements(auto& Renderer)
{
    const auto& Mobile = Renderer.GetResolvedCaps();
    const auto& Live = Sh::FVSMTraits::Requirements;
    EXPECT(CheckRenderRequirements(FCSMPolicy::Requirements, Mobile));
    EXPECT(!CheckRenderRequirements(Live, Mobile));
    FVSMProbe Probe;
    const auto Registered = Renderer.GetFeatureCount();
    EXPECT(!Renderer.AttachExternalFeature(&Probe));
    EXPECT(!Probe.Attached && Renderer.GetFeatureCount() == Registered);
    EXPECT(Renderer.GetLastError().find("Shadow.VSM") != std::string_view::npos);
    EXPECT(Renderer.GetLastError().find("MultiDrawIndirect") != std::string_view::npos);
    EXPECT(Renderer.GetLastError().find("Bindless") != std::string_view::npos);

    // Profile restrictions must still win on hardware that supports MDI.
    auto Caps = Mobile;
    auto& Device = Caps.Raw;
    Device.bBindless = Device.bMultiDrawIndirect = true;
    Device.bDrawIndirectCount = Device.bDrawIndirectFirstInstance = true;
    Device.MaxBindlessTextures = 1;
    Device.MaxIndirectDrawCount = 2;
    Device.ShaderFormat = ERHIShaderFormat::SpirV;
    Device.MaxVertexClipDistances = 4;
    Device.MaxPushConstantBytes = 84;
    Device.MaxComputeWorkGroupInvocations = 64;
    Device.MaxComputeWorkGroupSize = {64, 8, 1};
    Device.MaxComputeWorkGroupCount = {256, 1, 1};
    Device.MaxStorageBufferRange = VirtualShadow::TableStride * 20ull;
    Device.MaxUniformBufferRange = VirtualShadow::SamplingRows * 16;
    Caps.bBindlessActive = true;
    std::string Missing;
    EXPECT(!CheckRenderRequirements(Live, Caps, &Missing));
    EXPECT(Missing.find("MultiDrawIndirect") != std::string::npos);
    Caps.bMultiDrawIndirectActive = true;
    EXPECT(CheckRenderRequirements(Live, Caps));
    for (const auto Format : {ERHIFormat::Unknown, ERHIFormat::R8G8B8A8_UNorm})
    {
        Caps.DepthFormat = Format;
        EXPECT(!CheckRenderRequirements(Live, Caps));
        EXPECT(CheckRenderRequirements(Sh::FPrebuiltVSMTraits::Requirements, Caps));
    }
    Caps.DepthFormat = ERHIFormat::D24_UNorm_S8_UInt;
    EXPECT(CheckRenderRequirements(Live, Caps));
    Caps.DepthFormat = ERHIFormat::D32_SFloat;
    EXPECT(CheckRenderRequirements(Live, Caps));
    Device.MaxBindlessTextures = 0;
    EXPECT(!CheckRenderRequirements(Live, Caps, &Missing));
    EXPECT(Missing.find("MaxBindlessTextures") != std::string::npos);
    Device.MaxBindlessTextures = 1;
    Caps.bBindlessActive = false;
    EXPECT(!CheckRenderRequirements(Live, Caps));
    const auto& Plain = Sh::FUntexturedVSMTraits::Requirements;
    EXPECT(CheckRenderRequirements(Plain, Caps));
    Device.MaxVertexClipDistances = 3;
    EXPECT(!CheckRenderRequirements(Plain, Caps, &Missing));
    EXPECT(Missing.find("MaxVertexClipDistances") != std::string::npos);
    Device.MaxVertexClipDistances = 4;
    Device.MaxPushConstantBytes = 83;
    EXPECT(!CheckRenderRequirements(Plain, Caps));
    Device.MaxPushConstantBytes = 84;
    Device.MaxComputeWorkGroupSize[1] = 7;
    EXPECT(!CheckRenderRequirements(Plain, Caps));
    Device.MaxTextureDimension2D = VirtualShadow::PageSize;

    // Existing shadow data only requires resources to bind the sampling packet.
    Caps.bUseShaderCompiler = false;
    Caps.bMultiDrawIndirectActive = false;
    Device.MaxVertexClipDistances = 0;
    Device.MaxPushConstantBytes = 0;
    EXPECT(!CheckRenderRequirements(Plain, Caps));
    EXPECT(CheckRenderRequirements(Sh::FPrebuiltVSMTraits::Requirements, Caps));
    --Device.MaxUniformBufferRange;
    EXPECT(!CheckRenderRequirements(Sh::FPrebuiltVSMTraits::Requirements, Caps));
}

void CheckGPUDrivenRequirements(const FResolvedRenderCaps& Caps, const FSurfaceImage& Image,
    const FGeometryBackend& Feature, const FLightingFeature& Lighting,
    const FAlphaFeature& Translucency)
{
    constexpr auto Resolve = FRasterFeature::FFeatureTraits::Requirements;
    constexpr auto Direct = FPlainRaster::FFeatureTraits::Requirements;
    constexpr auto Grid = TLightCullingTraits<true, false>::Requirements;
    constexpr auto Reservoir = TLightCullingTraits<false, true>::Requirements;
    auto Reduced = Caps;
    Reduced.Raw.MaxPushConstantBytes = 91;
    EXPECT(!CheckRenderRequirements((TVisibilityTraits<true, true, false>::Requirements), Reduced));
    EXPECT(!CheckRenderRequirements((TVisibilityTraits<true, false, false>::Requirements), Reduced));
    Reduced.Raw.MaxPushConstantBytes = 92;
    EXPECT(CheckRenderRequirements((TVisibilityTraits<true, false, false>::Requirements), Reduced));
    EXPECT(CheckRenderRequirements((TVisibilityTraits<true, true, false>::Requirements), Reduced));
    Reduced = Caps;
    Reduced.Raw.MaxComputeWorkGroupCount[0] = 1835;
    EXPECT(!CheckRenderRequirements(Grid, Reduced) && CheckRenderRequirements(Reservoir, Reduced));
    Reduced.Raw.MaxComputeWorkGroupCount[0] = 32;
    EXPECT(CheckRenderRequirements(Resolve, Reduced));
    --Reduced.Raw.MaxComputeWorkGroupCount[0];
    EXPECT(!CheckRenderRequirements(Resolve, Reduced) && CheckRenderRequirements(Direct, Reduced));
    Reduced = Caps;
    Reduced.Raw.MaxStorageBufferRange = 4131;
    EXPECT(!CheckRenderRequirements(Resolve, Reduced) && CheckRenderRequirements(Direct, Reduced));
    Reduced = Caps;
    Reduced.Raw.MaxComputeWorkGroupSize[1] = 7;
    EXPECT(!CheckRenderRequirements(Resolve, Reduced) && CheckRenderRequirements(Direct, Reduced));
    const auto Geometry = Feature.GetRequirements();
    const auto Light = Lighting.GetRequirements();
    const auto Blend = Translucency.GetRequirements();
    EXPECT(Geometry.MinBindlessTextures == Image.BindlessIndex + 1u && Geometry.MinTextureDimension2D == 2);
    auto Limit = Caps;
    Limit.Raw.ShaderFormat = ERHIShaderFormat::Dxil;
    for (const auto& R : {Geometry, Light, Blend})
    {
        EXPECT(CheckRenderRequirements(R, Caps));
        EXPECT(!CheckRenderRequirements(R, Limit));
    }

    Limit = Caps;
    EXPECT(Limit.Raw.bMultiDrawIndirect);
    Limit.bMultiDrawIndirectActive = false;
    std::string Missing;
    EXPECT(!CheckRenderRequirements(Geometry, Limit, &Missing));
    EXPECT(Missing.find("MultiDrawIndirect") != std::string::npos && Missing.find("disabled") != std::string::npos);
    EXPECT(!CheckRenderRequirements(Blend, Limit));
    EXPECT(CheckRenderRequirements(Light, Limit));
    Limit = Caps;
    Limit.Raw.bDrawIndirectCount = false;
    EXPECT(!CheckRenderRequirements(Geometry, Limit));
    EXPECT(CheckRenderRequirements(Blend, Limit));

    Limit = Caps;
    Limit.Raw.MaxPushConstantBytes = 128;
    EXPECT(CheckRenderRequirements(Geometry, Limit));
    Limit.Raw.MaxPushConstantBytes = 127;
    EXPECT(!CheckRenderRequirements(Geometry, Limit));
    Limit.Raw.MaxPushConstantBytes = 112;
    EXPECT(CheckRenderRequirements(Blend, Limit));
    Limit.Raw.MaxPushConstantBytes = 111;
    EXPECT(!CheckRenderRequirements(Blend, Limit));
    // A consumer needs the selected sampling layouts, never the device
    // features used only by rasterization, page generation or skinning.
    const auto Bare = TLightingRenderFeature<TLightResolve<Sh::TShadowPipeline<>>>{}.GetRequirements();
    const auto Cascaded = TLightingRenderFeature<TLightResolve<FCascadesOnly>>{}.GetRequirements();
    Limit = Caps;
    Limit.bBindlessActive = Limit.bMultiDrawIndirectActive = false;
    Limit.Raw.bDrawIndirectCount = Limit.Raw.bDrawIndirectFirstInstance = false;
    Limit.Raw.MaxVertexClipDistances = 0;
    Limit.Raw.MaxUniformBufferRange = VirtualShadow::SamplingRows * sizeof(FShaderFloat4);
    Limit.Raw.MaxStorageBufferRange = VirtualShadow::TableStride * sizeof(std::uint32_t);
    Limit.Raw.MaxTextureDimension2D = VirtualShadow::PageSize;
    EXPECT(CheckRenderRequirements(Light, Limit));
    --Limit.Raw.MaxStorageBufferRange;
    EXPECT(!CheckRenderRequirements(Light, Limit));
    ++Limit.Raw.MaxStorageBufferRange;
    --Limit.Raw.MaxTextureDimension2D;
    EXPECT(!CheckRenderRequirements(Light, Limit));
    ++Limit.Raw.MaxTextureDimension2D;
    --Limit.Raw.MaxUniformBufferRange;
    EXPECT(!CheckRenderRequirements(Light, Limit));
    Limit.Raw.MaxUniformBufferRange = GPUDriven::LightingShaders::LightingRows * sizeof(FShaderFloat4);
    EXPECT(CheckRenderRequirements(Bare, Limit) && CheckRenderRequirements(Cascaded, Limit));
    --Limit.Raw.MaxUniformBufferRange;
    EXPECT(!CheckRenderRequirements(Bare, Limit) && !CheckRenderRequirements(Cascaded, Limit));

    // Check each optional texture independently using declarations only. Never
    // submit the synthetic slot or dimensions to the material service.
    for (auto Field : {&FSurface::Albedo, &FSurface::NormalMap, &FSurface::ORM, &FSurface::EmissionMap})
    {
        FSurface Surface{Ground};
        auto& Texture = Surface.*Field;
        Texture = Image;
        Texture.BindlessIndex = FMaterialTextureRef::KSlotMask;
        Texture.Desc.Height = 257;
        const FGeometry Configured({Surface});
        const auto R = Configured.GetRequirements();
        EXPECT(R.MinBindlessTextures == FMaterialTextureRef::KSlotMask + 1u && R.MinTextureDimension2D == 257);
        Limit = Caps;
        Limit.Raw.MaxBindlessTextures = R.MinBindlessTextures;
        Limit.Raw.MaxTextureDimension2D = 257;
        EXPECT(CheckRenderRequirements(R, Limit));
        --Limit.Raw.MaxBindlessTextures;
        EXPECT(!CheckRenderRequirements(R, Limit));
        ++Limit.Raw.MaxBindlessTextures;
        Limit.Raw.MaxTextureDimension2D = 256;
        EXPECT(!CheckRenderRequirements(R, Limit));
    }
}

void WaitForPrograms(FGeometryBackend& Feature, IMaterialService& Material)
{
    const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!Feature.IsReady())
    {
        Material.PumpAsyncCompilations();
        if (!Material.GetStats().PendingCompiles || std::chrono::steady_clock::now() > Deadline)
        {
            if (Feature.IsReady()) return;
            FMaterialServiceInspectSnapshot Info;
            Material.GetInspectSnapshot(Info);
            for (const auto& Job : Info.Jobs)
                std::fprintf(stderr, "%s %s %s\n", Job.DebugName.c_str(), Job.Diagnostic.Message.c_str(),
                    Job.Diagnostic.RawCompilerLog.c_str());
            throw std::runtime_error("GPUDriven shader compilation failed or timed out");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// A project chooses the shadow source independently of the renderer.
// Requests borrow the test's data only for the current graph declaration.
struct FTestShadowInputTraits
{
    static constexpr std::string_view Name = "Test.ShadowInput";
    static constexpr int Order = 10;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
};

struct FTestShadowInput final : TRenderFeatureBase<FTestShadowInputTraits>
{
    enum class EMode { Full, Untextured, PrebuiltOnly, MismatchedCSM };
    EMode Mode = EMode::Full;
    const FVirtualShadows* Prebuilt = nullptr;
    Sh::FLiveVSM* Live = nullptr;
    const Sh::FCascades* Cascades = nullptr;

    void Reset() noexcept { Mode = EMode::Full; Prebuilt = nullptr; Live = nullptr; Cascades = nullptr; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (!Ctx.Blackboard) return Ctx.RequestAbort();
        auto& Board = *Ctx.Blackboard;
        if (Live)
        {
            const auto* View = Board.Find<FView>();
            if (!View || !View->Lighting) return Ctx.RequestAbort();
            Live->ViewProjection = View->ViewProjection;
            Live->Camera = View->Lighting->Camera;
            Live->Direction = {-View->Sun[0], -View->Sun[1], -View->Sun[2]};
        }
        if (Mode == EMode::PrebuiltOnly)
        {
            if (Live || !Prebuilt) return Ctx.RequestAbort();
            Board.Emplace<Sh::TShadowRequests<Sh::FPrebuiltVSMTraits>>().Main = Prebuilt;
        }
        else if (Live || Prebuilt)
        {
            auto& Request = Board.Emplace<Sh::FVSMRequest>(Sh::FVSMRequest{Prebuilt, Live});
            if (Mode == EMode::Untextured)
                Board.Emplace<Sh::TShadowRequests<Sh::FUntexturedVSMTraits>>().Main = &Request;
            else
                Board.Emplace<Sh::TShadowRequests<Sh::FVSMTraits>>().Main = &Request;
        }
        if (Mode == EMode::MismatchedCSM)
        {
            if (!Cascades || Live || Prebuilt) return Ctx.RequestAbort();
            Board.Emplace<Sh::TShadowRequests<Sh::FPrebuiltCSMTraits>>().Main = Cascades;
        }
        else if (Cascades)
        {
            auto& Request = Board.Emplace<Sh::FCSMRequest>(Sh::FCSMRequest{*Cascades});
            Board.Emplace<Sh::TShadowRequests<FCSMPolicy>>().Main = &Request;
        }
    }
};

struct FRun
{
    FAssets& Assets;
    FTaskSystem& Tasks;
    FTestShadowInput& ShadowInput;
    FView View{};
    std::vector<std::byte> Pixels;
    FRenderBudgetPlan Budget{};
    const IRenderFeature* ShadowStage = nullptr;
    const IRenderFeature* LightStage = nullptr;
    FRDGExecution Enqueue(std::uint32_t Mask, float Scale, float Offset)
    {
        auto& Renderer = Assets.Renderer;
        View.VisibilityMask = Mask;
        View.ViewProjection[0] = View.ViewProjection[5] = Scale;
        View.ViewProjection[12] = Offset;
        const auto Number = Tasks.Frame() + 1;
        EXPECT(Tasks.Advance(Number).Frame == Number);
        auto Result = Renderer.RenderFrame(Tasks, {.UserFrameData = &View,.Budget=Budget});
        if (!Result)
        {
            const auto Error = Renderer.GetLastError();
            std::fprintf(stderr, "GPUDriven mask %u submission failed: %.*s\n", Mask, static_cast<int>(Error.size()), Error.data());
        }
        EXPECT(Result);
        return Result;
    }

    void Read(std::size_t Slot)
    {
        std::uint32_t W{}, H{};
        EXPECT(Assets.Renderer.GetRDG()->ReadbackRenderTarget("Output.Color", Slot, W, H, Pixels));
        EXPECT(W == Side && H == Side && Pixels.size() == W * H * sizeof(FPixel));
    }

    void Draw(std::uint32_t Mask, FCounts Expected, float Scale = 1, float Offset = 0)
    {
        auto& Device = Assets.Device;
        const auto Before = Device.GetCounters();
        const auto Result = Enqueue(Mask, Scale, Offset);
        EXPECT(Assets.Renderer.WaitForSubmissions());
        EXPECT(Result.GetStatus() == ERDGSubmitStatus::Accepted);
        EXPECT(Result.GetSubmitResult().Presentation == ERHIPresentationResult::NotRequested);
        const auto After = Device.GetCounters();
        EXPECT(Before.BlockingUploads == After.BlockingUploads && Before.Readbacks == After.Readbacks);
        // The synchronous color capture follows all graphics commands, including
        // Test.CopyCounts. Only now may the mapped counter buffer be read.
        Read(Result.Slot);
        Assets.Probe->Check(Device, *View.Scene, Expected);
        EXPECT(Device.GetCounters().ValidationErrors == 0);
    }

    void Pixel(float X, FPixel Expected) const
    {
        const auto Index = static_cast<unsigned>((X + 1.f) * .5f * Side);
        EXPECT(Index < Side);
        const auto Start = (Side / 2 * Side + Index) * sizeof(FPixel);
        for (unsigned I = 0; I < 4; ++I)
        {
            const unsigned Actual = std::to_integer<unsigned>(Pixels[Start + I]);
            if (Actual != Expected[I])
                std::fprintf(stderr, "Mask %u x=%g channel %u value %u expected %u\n",
                    View.VisibilityMask, X, I, Actual, unsigned(Expected[I]));
            EXPECT(Actual == Expected[I]);
        }
    }

    void Fixed()
    {
        View.Scene = BuildScene(EScene::Fixed);
        View.Heights = {&Assets.HeightImage, 1};
        Draw(Skin, {0, 2, 0, 0});
        Pixel(-.66f, Red);
        Pixel(-.30f, Blue);
        Pixel(.18f, Clear);
        Draw(Spline, {0, 0, 2, 0});
        Pixel(-.18f, Clear);
        Pixel(.30f, Blue);
        Pixel(.66f, Green);
        Draw(Landscape, {0, 0, 0, 1});
        Pixel(-.66f, Cyan);
        Pixel(.66f, Cyan);
        Pixel(.95f, Clear);
        Draw(Skin | Spline | Landscape, {0, 2, 2, 1});
        Pixel(-.66f, Red);
        Pixel(-.30f, Blue);
        Pixel(.30f, Cyan);
        Pixel(.66f, Cyan);
        Draw(Skin | Spline, {0, 1, 1, 0}, .5f);
        Pixel(-.24f, Yellow);
        Pixel(.24f, Yellow);
        Draw(Static, {});
        EXPECT(std::ranges::all_of(Pixels, [](auto B) { return B == std::byte{}; }));
        Draw(Skin | Spline | Landscape, {}, 1, 3);
        EXPECT(std::ranges::all_of(Pixels, [](auto B) { return B == std::byte{}; }));
        // The skin is fully outside. The spline straddles the left edge.
        Draw(Skin | Spline, {0, 0, 2, 0}, 1, -1.2f);
        Pixel(-.9f, Blue);
        Pixel(-.54f, Green);
    }

    void Rigid()
    {
        View.Scene = BuildScene(EScene::All);
        Draw(Static, {2});
        Pixel(-.18f, Red);
        Pixel(.18f, Green);
        // Two uses of one external texture count once. Shrinking either
        // budget must reject even on a warm slot. At exact capacity the
        // same scene must recover without dropping a visible draw.
        const auto TextureBytes = RHI::Texture2DPayloadBytes(Assets.Albedo.Desc);
        const auto DeviceBytes = Assets.Probe->DeviceResidentBytes;
        EXPECT(Assets.Probe->MaterialTextures == 1 && Assets.Probe->MaterialTextureBytes == TextureBytes);
        EXPECT(TextureBytes && DeviceBytes);
        for (bool Texture : {true,false})
        {
            View.Residency = {DeviceBytes - !Texture, TextureBytes - Texture};
            Tasks.Advance(Tasks.Frame()+1);
            EXPECT(!Assets.Renderer.RenderFrame(Tasks,{.UserFrameData=&View}));
        }
        View.Residency = {DeviceBytes,TextureBytes};
        Draw(Static, {2});
        Pixel(-.18f, Red);
        View.Residency = {};
        // The same cyan texture is a tangent-space (-1,1,1) normal on the
        // left section and albedo on the terrain. The right has a flat normal.
        View.Sun = {-1, 0, 0, 1};
        Draw(Static, {2});
        Pixel(-.18f, {147, 0, 0, 255});
        Pixel(.18f, {0, 0, 0, 255});
        View.Sun = {0, 0, 1, 0};
        Draw(Dynamic, {2});
        Pixel(-.18f, Blue);
        Pixel(.18f, Green);
        Draw(Instances, {4});
        Pixel(-.66f, Red);
        Pixel(-.30f, Blue);
        Pixel(.30f, Red);
        Pixel(.66f, Red);
        Pixel(0, Clear);
        Draw(Foliage, {4});
        Pixel(-.66f, Green);
        Pixel(-.30f, Blue);
        Pixel(.30f, Green);
        Pixel(.66f, Red);
        Draw(Cluster, {1});
        Pixel(.18f, Yellow);
        View.LodScale = .5f;
        Draw(Instances, {2});
        Pixel(-.48f, Yellow);
        View.LodScale = 1.f;
        Draw(Instances, {2}, .5f);
        Pixel(-.24f, Yellow);
        Pixel(.24f, Yellow);
        Draw(Instances, {2}, 1, 1.2f);
        Pixel(.54f, Red);
        Pixel(.90f, Blue);
        // Changing the first batch changes every fixed stream's base instance.
        Draw(Skin | Spline | Landscape, {0, 2, 2, 1});
        Pixel(-.66f, Red);
        Pixel(-.30f, Blue);
        Pixel(.66f, Cyan);
    }

    void Recovery()
    {
        auto& Probe = *Assets.Probe;
        using EReject = FCountProbe::EReject;
        auto& Renderer = Assets.Renderer;
        const auto Reject = [&](EReject Stage)
        {
            Probe.Reject = Stage;
            Probe.DidReject = false;
            const auto Number = Tasks.Frame() + 1;
            EXPECT(Tasks.Advance(Number).Frame == Number);
            EXPECT(!Renderer.RenderFrame(Tasks, {.UserFrameData = &View}));
            EXPECT(Probe.DidReject == (Stage != EReject::None));
            Probe.Reject = EReject::None;
        };

        // Give both slots independent, same-size packets. A rejected graph
        // must not leak writes into the older view or poison a subsequent draw.
        std::array<std::shared_ptr<const FScene>, 2> Original;
        for (auto& Scene : Original)
        {
            Scene = BuildScene(EScene::All);
            View.Scene = Scene;
            Draw(Static, {2});
        }
        const auto Changed = [&]
        {
            auto Scene = std::make_shared<FScene>(*Original.front());
            for (auto& C : Scene->Candidates) C.Draw.MaterialIndex = 2;
            View.Scene = std::move(Scene);
        };
        Changed();
        const std::weak_ptr<const FScene> Abandoned = View.Scene;
        Reject(EReject::BeforeExecute);
        for (const auto& Scene : Original)
        {
            View.Scene = Scene;
            Draw(Static, {2});
            Pixel(-.18f, Red);
        }
        EXPECT(Abandoned.expired());

        Changed();
        Reject(EReject::AfterUpload);
        Draw(Static, {2});
        Pixel(-.18f, Blue);
        Pixel(.18f, Blue);

        // Admission wrote host tables, but recording prevented all copies.
        // Reuse the exact same packet from the other slot and verify that
        // collapsing all triangles replaced the previous index buffer.
        auto ChangedIndices = std::make_shared<FScene>(*Original.front());
        std::ranges::fill(ChangedIndices->Indices,0u);
        View.Scene = ChangedIndices;
        Probe.Reject = EReject::Recording;
        const auto Fault = Enqueue(Static,1,0);
        EXPECT(!Renderer.GetRDG()->WaitForSubmissions() && Fault.GetStatus()==ERDGSubmitStatus::Failed);
        EXPECT(Fault.GetFailure().Stage==ERDGFailureStage::Recording && Probe.DeviceCopyBytes);
        Probe.Reject = EReject::None;
        Draw(Static,{2});
        EXPECT(Probe.DeviceCopyBytes && Probe.DeviceCopyRanges);
        Pixel(-.18f,Clear);
        Pixel(.18f,Clear);
        Draw(Static,{2});
        EXPECT(!Probe.DeviceCopyBytes && !Probe.DeviceCopyRanges);
        Pixel(-.18f,Clear);
        Pixel(.18f,Clear);

        View.LodScale = 0.f;
        Reject(EReject::None);
        View.LodScale = std::numeric_limits<float>::infinity();
        Reject(EReject::None);
        View.LodScale = 1.f;
        // A foreign scene with an invalid window and a missing heightmap
        // must both stop declaration. Reusing the previous view remains safe.
        auto Invalid = std::make_shared<FScene>(*Original.front());
        ++Invalid->Batches.front().Count;
        View.Scene = Invalid;
        Reject(EReject::None);
        View.Scene = Original.front();
        View.Heights = {};
        View.VisibilityMask = Landscape;
        Reject(EReject::None);
        View.Heights = {&Assets.HeightImage, 1};
        Draw(Static, {2});
        Pixel(-.18f, Red);
        Pixel(.18f, Green);
    }

    void CheckGrid(int Offset, unsigned Rotation = 0) const
    {
        for (unsigned Y = 0; Y < Side; ++Y)
        {
            for (unsigned X = 0; X < Side; ++X)
            {
                const int Source = static_cast<int>(X) - Offset * static_cast<int>(Side / 2);
                auto Expected = Clear;
                if (Source >= 0 && Source < static_cast<int>(Side))
                {
                    const auto Bits = Pattern(static_cast<unsigned>(Source) / 2, Y);
                    const auto Row = (Source & 1) ? (Bits & 2u ? 3u : 1u) : (Bits & 1u ? 2u : 0u);
                    Expected = GridColors[(Row + Rotation) % GridColors.size()];
                }
                const auto Index = (Y * Side + X) * sizeof(FPixel);
                if (!std::equal(Expected.begin(), Expected.end(), Pixels.begin() + Index,
                    [](auto A, auto B) { return A == std::to_integer<unsigned>(B); }))
                {
                    std::fprintf(stderr, "Grid pixel (%u,%u) at offset %d rotation %u differs\n", X, Y, Offset, Rotation);
                    throw std::runtime_error("GPUDriven grid mismatch");
                }
            }
        }
    }

    void MixedGrid()
    {
        using Clock=std::chrono::steady_clock;
        const auto Start=Clock::now();
        const auto Mixed=BuildScene(EScene::Grid,false,{},true);
        const auto Us=std::chrono::duration<double,std::micro>(Clock::now()-Start).count();
        EXPECT(Mixed->Batches.size()==1);
        for (const auto& C : Mixed->Candidates)
            EXPECT(C.Intent.Flags==C.Draw.ObjectIndex % 64);
        const auto Saved=View;
        View={};
        View.Scene=Mixed;
        // Every combination shares the grid's original materials and batch.
        for (bool Indirect : {false,true})
        {
            View.IndirectCapture=Indirect;
            Draw(Instances,{GridSize});
            const auto Bit=Indirect ? ERenderParticipation::ContributeGI : ERenderParticipation::MainView;
            for (unsigned I=0; I<GridSize; ++I)
            {
                const auto Bits=Pattern(I%Columns,I/Columns);
                for (unsigned K : {0u,1u})
                {
                    const auto Row=K ? (Bits&2u ? 3u : 1u) : (Bits&1u ? 2u : 0u);
                    const auto Expected=(I & static_cast<unsigned>(Bit)) ? GridColors[Row] : Clear;
                    const auto PixelIndex=(I*2+K)*4;
                    for (unsigned J=0;J<4;++J)
                        EXPECT(std::to_integer<unsigned>(Pixels[PixelIndex+J])==Expected[J]);
                }
            }
        }
        // Replacing one intent cannot change any other pixel or re-upload
        // vertices. Alternate all slots before measuring the edit.
        View.IndirectCapture=false;
        for (unsigned I=0;I<4;++I) Draw(Instances,{GridSize});
        const auto Before=Pixels;
        auto Changed=std::make_shared<FScene>(*Mixed);
        for (auto& Item : Changed->Candidates)
            if (Item.Draw.ObjectIndex==0) Item.Intent.Set(ERenderParticipation::MainView,true);
        View.Scene=Changed;
        Draw(Instances,{GridSize+2});
        EXPECT(!std::equal(Pixels.begin(),Pixels.begin()+8,Before.begin()));
        EXPECT(std::equal(Pixels.begin()+8,Pixels.end(),Before.begin()+8));
        EXPECT(!Assets.Probe->VertexUploadBytes && !Assets.Probe->IndexUploadBytes);
        const auto Fork=Assets.Probe->ResidentUploadBytes;
        // The hot read-only table may still be bound by another flight.
        // Its first write then needs private storage, but not new geometry.
        EXPECT(Fork && Fork<=sizeof(FCandidate)*Mixed->Candidates.size());
        std::uint64_t Bytes=0;
        for (unsigned I=0; I<8; ++I)
        {
            auto Next=std::make_shared<FScene>(*Changed);
            for (auto& Item : Next->Candidates)
                if (Item.Draw.ObjectIndex==I+2) Item.Intent.Set(ERenderParticipation::CastShadow,!((I+2)&4u));
            View.Scene=Next;
            Draw(Instances,{GridSize+2});
            EXPECT(!Assets.Probe->VertexUploadBytes && !Assets.Probe->IndexUploadBytes);
            Bytes=Assets.Probe->ResidentUploadBytes;
            if (I>=4) EXPECT(Bytes && Bytes<=4096);
        }
        std::printf("GPUDriven participation instances=%u combinations=64 batches=1 build_us=%.2f fork_bytes=%llu edit_bytes=%llu\n",
            GridSize,Us,static_cast<unsigned long long>(Fork),static_cast<unsigned long long>(Bytes));
        View=Saved;
    }

    void Grid()
    {
        using Clock = std::chrono::steady_clock;
        const auto Start = Clock::now();
        View.Scene = BuildScene(EScene::Grid);
        const double BuildUs = std::chrono::duration<double, std::micro>(Clock::now() - Start).count();
        View.Heights = {};
        Draw(Instances, {2 * GridSize});
        CheckGrid(0);
        for (int Offset : {-1, 1})
        {
            Draw(Instances, {GridSize}, 1, static_cast<float>(Offset));
            CheckGrid(Offset);
        }
        Draw(Instances, {}, 1, 3);
        EXPECT(std::ranges::all_of(Pixels, [](auto B) { return B == std::byte{}; }));

        // Exclude the test pass from the hot graph. Warm past idle retirement
        // of the different allocations used by the preceding mesh tests.
        auto& Renderer = Assets.Renderer;
        auto& Device = Assets.Device;
        EXPECT(Renderer.DetachExternalFeature(Assets.Probe));
        Assets.Probe = nullptr;
        constexpr unsigned Warmup = 72, Frames = 64;
        constexpr std::array Offsets{1.f, -1.f, 0.f, 0.f};
        for (unsigned I = 0; I < Warmup; ++I) Enqueue(Instances, 1, Offsets[I % Offsets.size()]);
        EXPECT(Renderer.WaitForSubmissions());

        FRHIResourceInspectStats Before{}, After{};
        Device.GetResourceInspectStats(Before);
        const auto Counters = Device.GetCounters();
        const auto Initial = Renderer.GetRDG()->GetTransientStats();
        std::array<FRDGExecution, Frames> Submitted;
        std::array<double, Frames> DriverUs;
        double DrawMs = 0;
        unsigned Timed = 0;
        const auto Begin = Clock::now();
        for (unsigned I = 0; I < Frames; ++I)
        {
            const auto Call = Clock::now();
            Submitted[I] = Enqueue(Instances, 1, Offsets[I % Offsets.size()]);
            DriverUs[I] = std::chrono::duration<double, std::micro>(Clock::now() - Call).count();
            for (const auto& Sample : Renderer.GetLastGpuTimings())
            {
                if (Sample.GraphId >= Submitted.front().GraphId && Sample.PassName == "GPUDriven.Opaque")
                {
                    DrawMs += Sample.DurationMs;
                    ++Timed;
                }
            }
        }
        EXPECT(Renderer.WaitForSubmissions());
        const auto SubmitUs = std::chrono::duration<double, std::micro>(Clock::now() - Begin).count() / Frames;
        const auto Final = Renderer.GetRDG()->GetTransientStats();
        Device.GetResourceInspectStats(After);
        std::ranges::sort(DriverUs);
        std::printf("GPUDriven instances=%u candidates=%zu warmup=%u graphs=%u grid_build_us=%.2f "
            "advance_render_p50_us=%.2f advance_render_p95_us=%.2f cpu_submit_avg_us=%.2f "
            "gpu_draw_samples=%u gpu_draw_avg_us=%.2f\n", GridSize, View.Scene->Candidates.size(), Warmup, Frames,
            BuildUs, DriverUs[Frames / 2], DriverUs[Frames * 95 / 100], SubmitUs, Timed, Timed ? DrawMs * 1000 / Timed : 0.);
        CheckSteady("resident", Before, After, Initial, Final, Counters, Submitted);
        Read(Submitted.back().Slot);
        CheckGrid(0);
        DynamicGrid(View.Scene);
    }

    void CheckSteady(const char* Mode, const FRHIResourceInspectStats& Before, const FRHIResourceInspectStats& After,
        const FRDGTransientStats& Initial, const FRDGTransientStats& Final, FRHICounters Counters,
        std::span<const FRDGExecution> Submitted) const
    {
        const auto& Device = Assets.Device;
        const auto Delta = [](std::uint64_t End, std::uint64_t StartValue)
        {
            return static_cast<unsigned long long>(End - StartValue);
        };
        std::printf("GPUDriven mode=%s RDG reuses buffer=%llu texture=%llu heap=%llu RHI creates/destroys "
            "buffer=%llu/%llu texture=%llu/%llu heap=%llu/%llu probes=%llu\n", Mode,
            Delta(Final.BufferReuses, Initial.BufferReuses), Delta(Final.TextureReuses, Initial.TextureReuses),
            Delta(Final.HeapReuses, Initial.HeapReuses), Delta(After.BufferCreates, Before.BufferCreates),
            Delta(After.BufferDestroys, Before.BufferDestroys), Delta(After.TextureCreates, Before.TextureCreates),
            Delta(After.TextureDestroys, Before.TextureDestroys), Delta(After.HeapCreates, Before.HeapCreates),
            Delta(After.HeapDestroys, Before.HeapDestroys), Delta(After.PlacementProbes, Before.PlacementProbes));
        for (const auto& Result : Submitted) EXPECT(Result.GetStatus() == ERDGSubmitStatus::Accepted);
        EXPECT(Device.GetCounters().BlockingUploads == Counters.BlockingUploads);
        EXPECT(Device.GetCounters().Readbacks == Counters.Readbacks);
        const auto Stable = [](const auto& A, const auto& B)
        {
            return A.BufferCreates == B.BufferCreates && A.BufferDestroys == B.BufferDestroys
                && A.TextureCreates == B.TextureCreates && A.TextureDestroys == B.TextureDestroys
                && A.HeapCreates == B.HeapCreates && A.HeapDestroys == B.HeapDestroys;
        };
        EXPECT(Stable(Before, After) && Before.PlacementProbes == After.PlacementProbes);
        EXPECT(Stable(Initial, Final) && Final.BufferReuses > Initial.BufferReuses && Final.TextureReuses > Initial.TextureReuses);
    }

    // A new scene for every submission. Cycling three permutations through
    // two slots makes even a stale per-slot upload produce a different image.
    void DynamicGrid(std::shared_ptr<const FScene> Base)
    {
        using Clock = std::chrono::steady_clock;
        auto& Renderer = Assets.Renderer;
        auto& Device = Assets.Device;
        EXPECT(Base && Base->Objects.size() == GridSize && Base->Candidates.size() == GridSize * 3);
        const auto Rotation = [](unsigned I) { return 1u + I % 3u; };
        const auto Replace = [&](unsigned I)
        {
            auto Next = std::make_shared<FScene>(*Base);
            for (auto& Candidate : Next->Candidates)
            {
                auto& Row = Candidate.Draw.MaterialIndex;
                Row = (Row + Rotation(I)) % static_cast<unsigned>(GridColors.size());
            }
            View.Scene = std::move(Next);
        };
        constexpr unsigned Warmup = 8, Frames = 64;
        for (unsigned I = 0; I < Warmup; ++I)
        {
            Replace(I);
            Enqueue(Instances, 1, 0);
        }
        EXPECT(Renderer.WaitForSubmissions());
        FRHIResourceInspectStats Before{}, After{};
        Device.GetResourceInspectStats(Before);
        const auto Counters = Device.GetCounters();
        const auto Initial = Renderer.GetRDG()->GetTransientStats();
        std::array<FRDGExecution, Frames> Submitted;
        std::array<std::weak_ptr<const FScene>, 2> Residents;
        double CopyUs = 0;
        const auto Begin = Clock::now();
        for (unsigned I = 0; I < Frames; ++I)
        {
            const auto Start = Clock::now();
            Replace(Warmup + I);
            CopyUs += std::chrono::duration<double, std::micro>(Clock::now() - Start).count();
            Submitted[I] = Enqueue(Instances, 1, 0);
            EXPECT(Submitted[I].Slot < Residents.size());
            Residents[Submitted[I].Slot] = View.Scene;
        }
        EXPECT(Renderer.WaitForSubmissions());
        const auto TotalUs = std::chrono::duration<double, std::micro>(Clock::now() - Begin).count();
        const auto Final = Renderer.GetRDG()->GetTransientStats();
        Device.GetResourceInspectStats(After);
        std::printf("GPUDriven mode=replaced instances=%u warmup=%u graphs=%u scene_copy_edit_avg_us=%.2f "
            "cpu_submit_avg_us=%.2f\n", GridSize, Warmup, Frames, CopyUs / Frames, (TotalUs - CopyUs) / Frames);
        CheckSteady("replaced", Before, After, Initial, Final, Counters, Submitted);

        // Inspect both final images after the measurement. Reading the older
        // slot first catches accidental overwrites of an in-flight scene.
        EXPECT(Submitted[Frames - 2].Slot != Submitted.back().Slot);
        for (unsigned I = Frames - 2; I < Frames; ++I)
        {
            Read(Submitted[I].Slot);
            CheckGrid(0, Rotation(Warmup + I));
        }
        Empty(Residents);
    }

    void SameFactory()
    {
        View.Scene = BuildScene(EScene::Pair);
        const auto Result = Enqueue(Skin, 1, 0);
        EXPECT(Assets.Renderer.WaitForSubmissions() && Result.GetStatus() == ERDGSubmitStatus::Accepted);
        Read(Result.Slot);
        Pixel(-.66f, Red);
        Pixel(-.30f, Blue);
        Pixel(0, Clear);
        Pixel(.30f, Yellow);
        Pixel(.66f, Green);
    }

    void Empty(const std::array<std::weak_ptr<const FScene>, 2>& Residents)
    {
        // Each accepted empty graph clears one slot and drops its resident.
        // Empty graphs have no counter pass.
        std::string Error;
        auto Backend = CreateBackend();
        EXPECT(Backend);
        View.Scene = Backend->Build({Publish({}), {}, {}, {}, {}, Materials}, Error);
        EXPECT(View.Scene && View.Scene->Batches.empty() && !Residents[0].expired() && !Residents[1].expired());
        for (unsigned I = 0; I < 2; ++I)
        {
            const auto ClearGraph = Enqueue(Instances, 1, 0);
            EXPECT(Assets.Renderer.WaitForSubmissions() && ClearGraph.GetStatus() == ERDGSubmitStatus::Accepted);
            Read(ClearGraph.Slot);
            EXPECT(std::ranges::all_of(Pixels, [](auto B) { return B == std::byte{}; }));
            EXPECT(ClearGraph.Slot < Residents.size() && Residents[ClearGraph.Slot].expired());
            EXPECT(Residents[1 - ClearGraph.Slot].expired() == (I == 1));
        }
    }
};

#include "GPUDrivenOcclusionTests.h"
#include "GPUDrivenStreamingTests.h"
#include "GPUDrivenResolutionTests.h"
#include "GPUDrivenDepthTests.h"
#include "GPUDrivenGeneratedGeometryTests.h"
#include "GPUDrivenProtocolTests.h"
#include "GPUDrivenInstanceWordTests.h"
#include "GPUDrivenMaterialInputTests.h"
#include "GPUDrivenGeneratedInstancesTests.h"
#include "GPUDrivenQuantizedTests.h"
#include "GPUDrivenSurfaceTests.h"
MAHO_BEGIN_SHADER_PARAMETERS(FWrongPassParameters)
    MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
    MAHO_SHADER_VALUE(FShaderFloat4, Sun)
MAHO_END_SHADER_PARAMETERS()
#include "GPUDrivenMotionTests.h"
#include "GPUDrivenChannelTests.h"
#include "GPUDrivenLandscapeTests.h"
#include "GPUDrivenVaryingTests.h"
#include "GPUDrivenResourceTests.h"
#include "GPUDrivenShadingTests.h"
#include "NanoMeshCutTests.h"
#include "GPUDrivenVirtualGeometryTests.h"
#include "GPUDrivenLightingTests.h"
#include "GPUDrivenVisibilityTests.h"
#include "GPUDrivenRefitTests.h"
#include "GPUDrivenPoseUpdateTests.h"
#include "GPUDrivenVariationTests.h"
#include "GPUDrivenSurfaceCacheTests.h"
#include "GPUDrivenVirtualShadowTests.h"
#include "GPUDrivenLiveShadowTests.h"
#include "GPUDrivenShadowSceneTests.h"
#include "GPUDrivenOITTests.h"
#include "GPUDrivenMatrixTests.h"

class FGPUDrivenTests final : public FEngineBase
{
    bool Workloads = false;
    bool OnParseCommandLine(int Count, const char* const* Args) override
    {
        Workloads = Count == 2 && std::string_view(Args[1]) == "--refit-workloads";
        return true;
    }
    int OnRun() override
    {
        if (Workloads) return Maho::GPUDriven::RefitWorkloads::Run();
        TestIncrementalPoses();
        TestIncrementalHierarchyRefit();
        auto Device = GetRHI();
        EXPECT(Device);
        std::optional<FGeometry> Feature;
        FCountProbe Probe;
        FTestShadowInput ShadowInput;
        FShadowPipeline::TProducer<Sh::FVSMTraits> VSM;
        FShadowPipeline::TProducer<Sh::FPrebuiltVSMTraits> PrebuiltVSM;
        FShadowPipeline::TProducer<Sh::FUntexturedVSMTraits> UntexturedVSM;
        {
            // Exercise the actual mobile policy on the same capable device
            // used below for GPU-driven rendering. No live producer is needed.
            using FMobilePolicy = RenderTests::FOfflineMobile;
            TRenderFramework<FMobilePolicy> Mobile;
            FRenderFrameworkDesc MobileDesc;
            MobileDesc.DebugName = "MobileShadowAdmission";
            MobileDesc.InitialExtent = {Side, Side};
            EXPECT(Mobile.AttachExternalFeature(&PrebuiltVSM));
            EXPECT(Mobile.Initialize(WorkerPool(), std::move(MobileDesc)));
            EXPECT(!Mobile.GetResolvedCaps().bMultiDrawIndirectActive);
            EXPECT(!CheckRenderRequirements(VirtualPath, Mobile.GetResolvedCaps()));
            EXPECT(CheckRenderRequirements(CascadePath, Mobile.GetResolvedCaps()));
            CheckVirtualShadowRequirements(Mobile);
            EXPECT(!Mobile.AttachExternalFeature(&VSM));
            EXPECT(Mobile.GetLastError().find("Shadow.VSM") != std::string_view::npos);
            EXPECT(Mobile.GetLastError().find("MultiDrawIndirect") != std::string_view::npos);
            EXPECT(Mobile.GetFeatureCount() == 1 && Mobile.GetActiveFeatureCount() == 1);
            Mobile.Shutdown();
            EXPECT(!Device->IsInitialized());
        }
        FShadowPipeline::TProducer<FCSMPolicy> CSM{LiveShadowTest::TestSilhouettes()};
        FCascadesOnly::TProducer<Sh::FPrebuiltCSMTraits> MismatchedCSM;
        FSelectionFeature Visibility;
        FRasterFeature Raster;
        FHZBFeature HZBPass;
        FRetestFeature Retest;
        TGIRenderFeature<FGI> GI;
        FBothLights Lights;
        FLightingFeature Lighting;
        FAlphaFeature Translucency;
        FPostProcessConfig Transform;
        Transform.ToneMapping = EToneMapping::Clamp;
        using FDesktopPost = TPostProcessRenderFeature<FDesktopPostProcessTraits>;
        FDesktopPost Post(Transform);
        std::optional<FDesktopPost> Optical;
        TOutputRenderFeature<FOutputTraits> Output;
        FRenderer Renderer;
        FRenderFrameworkDesc Desc;
        Desc.DebugName = "GPUDriven";
        Desc.InitialExtent = {Side, Side};
        Desc.FramesInFlight = 2;
        if (!Renderer.Initialize(WorkerPool(), std::move(Desc)))
        {
            const auto Error = Renderer.GetLastError();
            std::fprintf(stderr, "GPUDriven initialization failed: %.*s\n", static_cast<int>(Error.size()), Error.data());
            return 1;
        }
        const auto& Caps = Renderer.GetResolvedCaps();
        EXPECT(Caps.bBindlessActive && Caps.bMultiDrawIndirectActive && Caps.bReverseZ);
        EXPECT(CheckRenderRequirements(VirtualPath, Caps) && CheckRenderRequirements(CascadePath, Caps));
        EXPECT(!Device->HasPresentationSurface() && Renderer.GetRDG()->GetSlotCount() == 2);
        FRHIResourceInspectStats Before{}, After{};
        Device->GetResourceInspectStats(Before);
        // Flat dispatch must saturate identically on LP64 and LLP64.
        EXPECT(ComputeFlatCullThreads(0, 4) == 0);
        EXPECT(ComputeFlatCullThreads(65, 1) == 128);
        EXPECT(ComputeFlatCullThreads(UINT32_MAX, UINT32_MAX) == UINT32_MAX);
        static_assert(RHI::GetFormatLinearSize(ERHIFormat::BC1_SRGB,5,7,1,1) == 32);
        static_assert(RHI::GetFormatLinearSize(ERHIFormat::ASTC_6x6_UNorm,7,7,1,1) == 64);
        static_assert(!RHI::GetFormatLinearSize(ERHIFormat::R16G16B16A16_SFloat, UINT32_MAX,UINT32_MAX,1,1));
        static_assert(RHI::Texture2DPayloadBytes({5,7,3,ERHIFormat::BC1_UNorm}) == 48);
        static_assert(!RHI::Texture2DPayloadBytes({5,7,4,ERHIFormat::BC1_UNorm}));
        static_assert(!RHI::Texture2DPayloadBytes({UINT32_MAX,UINT32_MAX,2,ERHIFormat::R8_UNorm}));
        CheckShadowVertices();
        CheckShadowScenePackets(Renderer, *Device);
        TestGPUDrivenAdmission(*Device);
        auto& Material = *Renderer.GetMaterial();
        const auto Initial = Material.GetStats();
        FAssets Assets{*Device, Renderer};
        Assets.Upload();
        {
            auto Conflict = Assets.Albedo;
            Conflict.Texture = Assets.HeightImage.Texture;
            FGeometry Bad({FSurface{Ground, {}, Assets.Albedo, Conflict}});
            EXPECT(!Renderer.AttachExternalFeature(&Bad));
            EXPECT(Bad.WasReleased() && !Renderer.GetFeatureCount());
        }
        {
            struct FWrongPass final : IMaterialPassTemplate
            {
                std::string_view GetName() const noexcept override { return "Test.WrongLayout"; }
                bool ShouldCompile(const FMaterialAsset&, const FMaterialStaticAnalysisResult&,
                    const IMaterialVertexFactory&) const noexcept override { return true; }
                std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset&,
                    const FMaterialStaticAnalysisResult&) const override { return {}; }
                FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&,
                    const IMaterialVertexFactory& VF, bool Bindless) const noexcept override
                {
                    // Valid for a material, missing the mesh recorder's visible rows.
                    return FMaterialPassBindingLayout::FromParameters<FWrongPassParameters>(VF, Bindless);
                }
                bool EmitStageGlsl(EShaderStageType, const FMaterialEmitContext&,
                    std::string&, std::string&) const override { return false; }
                FMaterialHash128 GetCodeHash() const noexcept override { return {}; }
            };
            struct FWrongTraits : TGeometryTraits<Translucency::FAlphaTraits>
            {
                static const Translucency::FPass* Pass()
                {
                    static const FWrongPass Shader;
                    static const auto Value = Translucency::FPass::Bind<Translucency::FAlphaTraits>(Shader);
                    return &Value;
                }
            };
            TGeometryRenderFeature<FWrongTraits> Bad({FSurface{Ground}});
            EXPECT(!Renderer.AttachExternalFeature(&Bad) && Bad.WasReleased()
                && Bad.GetAttachError().find("Translucency pass layout") != std::string_view::npos);
        }
        {
            for (const char* Code : {"discard;", "surf.Opacity = 0.0;", "ao = fwidth(uv.x);", "#define X 1", "}",
                                      "surf.BaseColor = PARAM_BaseColor.xyz;", "ao = texelFetch(test,0).x;"})
            {
                FSurface Invalid{Ground};
                Invalid.Program.Body = Code;
                FGeometry Bad({Invalid});
                EXPECT(!Renderer.AttachExternalFeature(&Bad) && Bad.WasReleased() && !Bad.GetAttachError().empty());
            }
        }
        {
            FSurface Invalid{Ground};
            Invalid.Program.Body = "// first line\nsurf.BaseColor = MissingSurfaceInput;";
            FGeometry Bad({Invalid});
            EXPECT(Renderer.AttachExternalFeature(&Bad));
            FMaterialCompileDiagnostic Diagnostic;
            const auto End = std::chrono::steady_clock::now()+std::chrono::seconds(30);
            while (Bad.GetProgramState(&Diagnostic) == EMaterialPermutationState::Pending
                && std::chrono::steady_clock::now()<End)
            {
                Material.PumpAsyncCompilations();
                std::this_thread::yield();
            }
            const auto State = Bad.GetProgramState(&Diagnostic);
            EXPECT(Renderer.DetachExternalFeature(&Bad));
            std::printf("GPUDriven bad expression section=%s line=%u %s\n", Diagnostic.Section.c_str(),
                Diagnostic.Line,Diagnostic.Message.c_str());
            EXPECT(State == EMaterialPermutationState::Failed && Diagnostic.Section=="SurfaceBody" && Diagnostic.Line==2);
            EXPECT(Bad.GetProgramState()==EMaterialPermutationState::Unavailable && Bad.WasReleased());
        }
        Feature.emplace(std::vector<FSurface>{
            {Left, {1, 0, 0, 1}, {}, Assets.Albedo}, {Right, {0, 1, 0, 1}}, {Override, {0, 0, 1, 1}},
            {Coarse, {1, 1, 0, 1}}, {Ground, {1, 1, 1, 1}, Assets.Albedo}
        });
        CheckGPUDrivenRequirements(Caps, Assets.Albedo, *Feature, Lighting, Translucency);
        EXPECT(Renderer.AttachExternalFeature(&Visibility));
        EXPECT(Renderer.AttachExternalFeature(&Raster));
        EXPECT(Renderer.AttachExternalFeature(&HZBPass));
        EXPECT(Renderer.AttachExternalFeature(&Retest));
        EXPECT(Renderer.AttachExternalFeature(&GI));
        EXPECT(Renderer.AttachExternalFeature(&Lights));
        EXPECT(Renderer.AttachExternalFeature(&ShadowInput));
        EXPECT(Renderer.AttachExternalFeature(&VSM));
        EXPECT(Renderer.AttachExternalFeature(&CSM));
        EXPECT(Renderer.AttachExternalFeature(&Lighting));
        EXPECT(Renderer.AttachExternalFeature(&Translucency));
        FPostProcessConfig Optics;
        Optics.ToneMapping = EToneMapping::LogLattice;
        Optics.DepthOfField = FDepthOfField{.05f,.036f,8.f,1.f,.1f,10.f,1.f};
        {
            FDesktopPost MissingLattice(Optics);
            EXPECT(!Renderer.AttachExternalFeature(&MissingLattice));
            EXPECT(!MissingLattice.GetAttachError().empty());
        }
        // Two blue slices, red runs along X and green along Y. Scene
        // primaries map to the middle of the log range. Twice the input
        // therefore saturates the cyclically permuted display channel.
        auto& Image = Assets.Lattice;
        Image.Desc = {4,2,1,ERHIFormat::R16G16B16A16_SFloat,
                      ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst,"Test.DisplayLattice"};
        Image.Texture = Device->CreateTexture(Image.Desc);
        EXPECT(Image.Texture.IsValid());
        std::array<std::array<std::uint16_t,4>,8> Samples{};
        for (unsigned I=0; I<Samples.size(); ++I)
        {
            Samples[I][0] = I & 2u ? 0x4000 : 0;
            Samples[I][1] = I & 1u ? 0x4000 : 0;
            Samples[I][2] = I & 4u ? 0x4000 : 0;
            Samples[I][3] = 0x3c00;
        }
        EXPECT(Device->UploadTextureBlocking(Image.Texture,std::as_bytes(std::span(Samples))));
        Optics.Lattice = Image.Texture;
        Optics.LatticeDesc = Image.Desc;
        {
            auto Bad = Optics;
            Bad.DepthOfField->FocusDistance = Bad.DepthOfField->Lens;
            FDesktopPost Singular(Bad);
            EXPECT(!Renderer.AttachExternalFeature(&Singular));
            EXPECT(!Singular.GetAttachError().empty());
        }
        Optical.emplace(Optics);
        EXPECT(Renderer.AttachExternalFeature(&*Optical));
        EXPECT(Renderer.AttachExternalFeature(&Output));
        Assets.Attach(*Feature, Probe);
        WaitForPrograms(*Feature, Material);
        EXPECT(Material.GetStats().InstanceCount == Initial.InstanceCount + Materials.size());
        FRun Run{Assets, TaskSystem(), ShadowInput, {}, {}};
        Run.ShadowStage = &VSM;
        Run.LightStage = &Lights;
        Run.View.Scene = BuildScene(EScene::Fixed);
        Run.View.Heights = {&Assets.HeightImage,1};
        Run.Draw(Skin | Spline, {0,2,2,0});
        Run.Pixel(-.66f, Green);
        Run.Pixel(-.30f, Red);
        Run.Pixel(.66f, Blue);
        Run.Pixel(.95f, Clear);
        bool SoftEdge = false;
        for (std::size_t I=3; I<Run.Pixels.size(); I+=sizeof(FPixel))
        {
            const auto Alpha = std::to_integer<unsigned>(Run.Pixels[I]);
            SoftEdge |= Alpha > 0 && Alpha < 255;
        }
        EXPECT(SoftEdge);
        EXPECT(Renderer.DetachExternalFeature(&Output));
        EXPECT(Renderer.DetachExternalFeature(&*Optical));
        EXPECT(Renderer.AttachExternalFeature(&Post));
        EXPECT(Renderer.AttachExternalFeature(&Output));
        Run.Fixed();
        Run.Rigid();
        TestGeneratedInstances(Run);
        TestGPUDrivenVariations(Run);
        std::printf("GPUDriven TestOcclusion\n");
        TestOcclusion(Run, HZBPass);
        std::printf("GPUDriven TestVirtualGeometry\n");
        TestVirtualGeometry(Run);
        std::printf("GPUDriven TestStreaming\n");
        TestStreaming(Run);
        std::printf("GPUDriven TestCaptures\n");
        TestCaptures(Run);
        TestDepthCaptures(Run);
        TestQuantizedMeshes(Run);
        std::printf("GPUDriven TestVirtualShadows\n");
        TestVirtualShadows(Run);
        std::printf("GPUDriven TestVisibility\n");
        TestVisibility(Run);
        Run.Recovery();
        Run.MixedGrid();
        Run.Grid();
        Run.SameFactory();
        std::printf("GPUDriven CheckLighting\n");
        EXPECT(Renderer.AttachExternalFeature(&PrebuiltVSM));
        EXPECT(Renderer.AttachExternalFeature(&MismatchedCSM));
        CheckLighting(Run);
        EXPECT(Renderer.DetachExternalFeature(&MismatchedCSM));
        EXPECT(Renderer.DetachExternalFeature(&PrebuiltVSM));
        std::printf("GPUDriven CheckSurfaceCache\n");
        CheckSurfaceCache(Run);
        TestLargeMaterial(Run);
        TestSurfaceModels(Run, Feature);
        TestMotion(Run);
        TestMaterialFrontend();
        TestAnimatedSurface(Run);
        TestMaterialChannels(Run);
        TestLandscapeLayers(Run);
        TestMaterialVaryings(Run);
        TestMaterialInputContract();
        TestMaterialProtocol(Run);
        TestRigidInstanceWord(Run);
        TestMaterialResources(Run);
        TestProjectShading(Run, Lights, Lighting);
        EXPECT(Renderer.AttachExternalFeature(&UntexturedVSM));
        TestLiveShadows(Run);
        EXPECT(Renderer.DetachExternalFeature(&UntexturedVSM));
        EXPECT(Assets.Release());
        EXPECT(Renderer.DetachExternalFeature(&Translucency));
        TestWeightedOIT(Run);
        EXPECT(Renderer.DetachExternalFeature(&Output));
        EXPECT(Renderer.DetachExternalFeature(&Post));
        EXPECT(Renderer.DetachExternalFeature(&Lights));
        EXPECT(Renderer.DetachExternalFeature(&GI));
        EXPECT(Renderer.DetachExternalFeature(&Retest));
        EXPECT(Renderer.DetachExternalFeature(&HZBPass));
        EXPECT(Renderer.DetachExternalFeature(&Raster));
        EXPECT(Renderer.DetachExternalFeature(&Visibility));
        EXPECT(Renderer.DetachExternalFeature(&Lighting));
        EXPECT(Renderer.DetachExternalFeature(&CSM));
        EXPECT(Renderer.DetachExternalFeature(&VSM));
        EXPECT(Renderer.DetachExternalFeature(&ShadowInput));
        EXPECT(Feature->WasReleased() && !Feature->IsReady() && !Renderer.GetFeatureCount());
        EXPECT(!Renderer.GetRDG()->HasRenderTarget("Output.Color"));
        const auto Restored = Material.GetStats();
        EXPECT(Restored.InstanceCount == Initial.InstanceCount && Restored.MaterialCount == Initial.MaterialCount);
        EXPECT(Restored.VertexFactoryCount == Initial.VertexFactoryCount
            && Restored.ShadingModelCount == Initial.ShadingModelCount && Restored.PassTemplateCount == Initial.PassTemplateCount);
        Device->GetResourceInspectStats(After);
        EXPECT(After.BindlessOccupiedCount == Before.BindlessOccupiedCount);
        EXPECT(Device->GetCounters().ValidationErrors == 0 && Device->GetCounters().ValidationWarnings == 0);
        Renderer.Shutdown();
        EXPECT(!Device->IsInitialized());
        TestGPUDrivenPipeline(WorkerPool(), TaskSystem(), *Device);
        std::printf("GPUDriven passed 8 proxy kinds, draw counts, RGBA, reverse depth and cleanup\n");
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FGPUDrivenTests)
