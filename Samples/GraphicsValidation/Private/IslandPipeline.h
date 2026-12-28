// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include "Scene.h"

#include <GPUDriven/GeometryRenderFeature.h>
#include <GPUDriven/ShadowCasters.h>
#include <LightingRenderFeature/LightingRenderFeature.h>
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>
#include <OutputRenderFeature/OutputRenderFeature.h>
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <ShadowRenderFeature/VSM.h>
#include <TranslucencyRenderFeature/TranslucencyRenderFeature.h>
#include <TemporalRenderFeature/TemporalRenderFeature.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <thread>
#include <utility>

namespace Maho::GraphicsValidation
{
namespace GD = GPUDriven;
using FShadows = Shadow::TShadowPipeline<Shadow::FVSMSampling>;
using FVisibility = GD::TVisibilityRenderFeature<GD::TVisibilityTraits<true,false,true>>;
using FRaster = GD::TMaterialResolveRenderFeature<GD::TMaterialResolveTraits<true,true>>;
using FIndirect = GD::TIndirectTraits<false>;
using FLights = GD::TLightCullingTraits<FShadows,FIndirect,false,true>;
using FLighting = GD::TDeferredLightingTraits<FLights>;

struct FShot
{
    const FCamera& Camera;
    bool Cut{}, Reject{}, Inspect{};
    FShaderFloat2 Jitter{};
    GD::FResidencyLimits Limits{};
    float Time{}, PreviousTime{};
    mutable bool RejectReached{};
};

struct FSourceTraits
{
    static constexpr std::string_view Name = "Replay.View";
    static constexpr int Order = -100;
    static constexpr bool Required = true;
    static constexpr auto Requirements = Shadow::FVSMTraits::Requirements;
};

class FSource final : public TRenderFeatureBase<FSourceTraits>
{
    const FScene& Scene;
    const FOptions& Options;
    std::unique_ptr<Shadow::IVirtualCasters> Casters;
    std::unique_ptr<VirtualShadow::ILiveShadowMap> Provider;
    std::array<FRHITextureHandle,2> History{};
    unsigned Current = 0;
    bool HasPrevious = false;
    GD::FOcclusion Occlusion{};
    Temporal::FHistory Reprojection;
    GD::FVisibility Visibility{};
    GD::FLighting Light{};
public:
    std::string Error;
    FSource(const FScene& In, const FOptions& InOptions) : Scene(In), Options(InOptions) {}

    bool OnAttach(const FRenderContext& Context) override
    {
        try
        {
            Casters = GD::CreateVirtualCasters(*Context.RHI,{*Scene.Geometry,Scene.Materials,~0u},Error,{},
                Options.LinearCasters ? 0u : 1024u);
            if (Casters) Provider = VirtualShadow::CreateLive(Context,{.PoolPagesXY=Options.ShadowPool,
                .Silhouettes=GD::CollectSilhouettes(Scene.Materials)},Error);
            if (Provider)
            {
                for (auto& T : History) T = Context.RHI->CreateTexture(GD::FOcclusion::Describe(Context.CurrentExtent));
                if (History[0].IsValid() && History[1].IsValid()
                    && (!Options.Temporal || Reprojection.Initialize(*Context.RHI,Context.CurrentExtent)))
                    return true;
            }
        }
        catch (...)
        {
            OnDetach(Context);
            throw;
        }
        OnDetach(Context);
        return false;
    }

    void OnDetach(const FRenderContext& Context) noexcept override
    {
        Reprojection.Shutdown();
        if (Provider) Provider->Shutdown();
        Casters.reset();
        Provider.reset();
        for (auto& T : History) if (T.IsValid()) Context.RHI->DestroyTexture(std::exchange(T,{}));
        HasPrevious = false;
    }

    void OnResize(const FRenderContext& Context, FRHIExtent2D Extent) override
    {
        // The framework drains the previous configuration before dispatch.
        // Material and geometry residency are independent of this extent.
        Reprojection.Shutdown();
        for (auto& T : History)
        {
            if (T.IsValid()) Context.RHI->DestroyTexture(std::exchange(T,{}));
            T = Context.RHI->CreateTexture(GD::FOcclusion::Describe(Extent));
            Require(T.IsValid(),"resize occlusion history");
        }
        Current=0;
        HasPrevious=false;
        if (Options.Temporal) Require(Reprojection.Initialize(*Context.RHI,Extent),"resize temporal history");
    }

    void OnDeviceFault() noexcept override
    {
        Reprojection.DeviceFault();
        if (Provider) Provider->OnDeviceFault();
        if (Casters) Casters->OnDeviceFault();
        Casters.reset();
        Provider.reset();
        History = {};
        HasPrevious = false;
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (!Ctx.Blackboard || !Ctx.UserFrameData) return Ctx.RequestAbort();
        const auto& Shot = *static_cast<const FShot*>(Ctx.UserFrameData);
        const auto& Camera = Shot.Camera;
        auto& View = Ctx.Blackboard->Emplace<GD::FView>();
        View.Scene = Scene.Geometry;
        View.MaterialTime = Shot.Time;
        View.PreviousMaterialTime = Shot.PreviousTime;
        View.Residency = Shot.Limits;
        View.Hierarchy = Scene.Hierarchy;
        if (Options.ProgramMaterials)
        {
            constexpr std::array LayerSettings{.35f};
            const auto Input=Ctx.Builder.CreateTransientBuffer(
                {sizeof(float),ERHIBufferUsage::Storage,ERHIMemoryUsage::CpuToGpu,"Island.LayerSettings"},
                std::as_bytes(std::span(LayerSettings)));
            if (!View.Resources.Bind("LayerSettings",Input)) return Ctx.RequestAbort();
        }
        View.Sun = {.6221773f,.65824574f,.4238020f,1};
        View.ViewProjection = Camera.VP;
        if (Options.Temporal)
        {
            auto& Projection = Ctx.Blackboard->Emplace<FTemporalViews>().Main;
            const Temporal::FCamera Lens{.ViewProjection=Camera.VP,.JitterPixels=Shot.Jitter,.CameraCut=Shot.Cut};
            if (!Reprojection.Prepare(Ctx,Lens,Projection)) return Ctx.RequestAbort();
            View.ViewProjection = Projection.RasterViewProjection;
            Ctx.Blackboard->Emplace<Temporal::FRequests>().Main = &Reprojection;
        }
        // Island v1, worldFx.skyLight. These are the authored colors,
        // not an inferred sky texture. Leave the incident SH calibration alone.
        if (Options.IsleSky)
            Light.Background = GD::FHemisphereBackground{
                {.11104854f,.28608414f,.81443367f}, {.068f,.149f,.435f}};
        Light.IncludeSceneLights = false;
        Light.SunRadiance = {3.14159f,2.645f,1.99f};
        Light.SkySH[0]={1.f,1.23f,1.8f};
        Light.SkySH[1]={.18f,.24f,.35f};
        Light.Camera = Camera.Eye;
        Light.Near = Camera.Near;
        Light.Far = Camera.Far;
        Light.Path = GD::ELightPath::MegaLights;
        Light.bRequireShadows = true;
        Visibility.Camera = Camera.Eye;
        Visibility.NearDistance = Camera.Near;
        View.Lighting = &Light;
        View.Visibility = &Visibility;
        Occlusion = {!Shot.Cut && HasPrevious ? History[Current^1] : FRHITextureHandle{},History[Current]};
        View.Occlusion = &Occlusion;
        Shadow::FShadowView ShadowView{View.ViewProjection,Camera.Eye,{-View.Sun[0],-View.Sun[1],-View.Sun[2]}};
        ShadowView.MaterialTime = View.MaterialTime;
        Shadow::FVSMSettings ShadowSettings{.CameraCut=Shot.Cut};
        if (Options.SoftSun)
        {
            // Apparent diameter for this art-directed sky. Keep the physical
            // default and the original replay settings for reference captures.
            ShadowSettings.Filter.SourceAngle=2.5f;
            ShadowSettings.Filter.Rays=8;
            ShadowSettings.Filter.Steps=6;
        }
        const auto* Request = Shadow::FVSMTraits::Prepare(Ctx.Builder,ShadowView,*Casters,*Provider,ShadowSettings);
        if (!Request) return Ctx.RequestAbort();
        Ctx.Blackboard->Emplace<Shadow::TShadowRequests<Shadow::FVSMTraits>>().Main = Request;
    }

    void DiscardPending()
    {
        if (Options.Temporal) Reprojection.Discard();
    }
    void Discard(std::uint64_t Previous)
    {
        if (!Options.Temporal) return;
        DiscardPending();
        Require(Reprojection.GetCommittedGraphId()==Previous,"cancelled graph changed history");
    }

    void Accept(const FRDGExecution& Execution)
    {
        Casters->Observe(Execution);
        Require(Provider->Observe(Execution),"shadow admission");
        if (Options.Temporal)
            Require(Reprojection.Observe(Execution) && Reprojection.Poll()==ERDGSubmitStatus::Accepted
                && Reprojection.GetCommittedGraphId()==Execution.GraphId,"history admission");
        HasPrevious = true;
        Current ^= 1;
    }
};

class FDevice
{
public:
    TServiceLease<IRHI> RHI = GetRHI();
    explicit FDevice(const FWorkerPool& Pool, HAL::FWindowSurface Surface = {})
    {
        Require(RHI && !RHI->IsInitialized(),"exclusive RHI unavailable");
        FRHIInitDesc Desc{};
        Desc.Surface = std::move(Surface);
        Desc.ParallelWorkerSlots = Pool.GetParallelSlotCount();
        Desc.FramesInFlight = 2;
        Require(RHI->Initialize(std::move(Desc)),"device initialization");
    }
    ~FDevice() { RHI->ShutdownDevice(); }
};

// Both the reference recorder and the real-time window assemble the same
// scene, material and lighting features. Only probes and final output differ.
template<class TBlend, bool MaterialMotion>
class TIslandPipeline
{
public:
    FSource Source;
    GD::TGeometryRenderFeature<GD::TGeometryTraits<TBlend,true,MaterialMotion>> Geometry;
    FVisibility Select;
    FRaster Raster;
    HZB::THZBRenderFeature<HZB::FComputeTraits> Depth;
    TGraphRenderFeature<GD::FRetestTraits> Retest;
    FShadows::TProducer<Shadow::FVSMTraits> Shadows;
    GD::TGIRenderFeature<FIndirect> GI;
    GD::TLightCullingRenderFeature<FLights> Lights;
    GD::TLightingRenderFeature<FLighting> Lighting;
    Translucency::TRenderFeature<TBlend> Transparent;
    Temporal::TTemporalRenderFeature<Temporal::FTemporalTraits> TemporalResolve;
    TPostProcessRenderFeature<FDesktopPostProcessTraits> Post;

    TIslandPipeline(const FScene& Scene, const FOptions& Options)
        : Source(Scene,Options), Geometry(Scene.Materials),
          Post(Options.Scene.empty() ? FPostProcessConfig{EToneMapping::Clamp}
              : FPostProcessConfig{EToneMapping::ACES,-.5f,.08f,1.f}) {}

    template<class R, class O, class TWait, class... TProbes>
    void Initialize(R& Renderer, O& Output, const FOptions& Options, const FWorkerPool& Pool,
                    TWait Pump, TProbes&... Probes)
    {
        const auto Wire = [&](auto&... Optional)
        {
            return Renderer.AssemblePipeline(Source,Geometry,Select,Raster,Depth,Retest,Shadows,GI,Lights,
                Lighting,Transparent,Optional...,Probes...,Post,Output);
        };
        Require(Options.Temporal ? Wire(TemporalResolve) : Wire(),"pipeline assembly");
        FRenderFrameworkDesc Desc;
        Desc.DebugName = "SceneReplay";
        Desc.InitialExtent = {Options.Width,Options.Height};
        Desc.bBorrowInitializedRHI = true;
        Desc.DeviceProfile.bUseGpuTimings = true;
        if (Options.SingleQueue) Desc.DeviceProfile.bPreferAsyncCompute = false;
        if (!Renderer.Initialize(Pool,std::move(Desc)))
            throw std::runtime_error(std::string(Renderer.GetLastError())+" "+Source.Error+" "+std::string(Geometry.GetAttachError()));
        const auto Deadline = FClock::now()+std::chrono::seconds(120);
        for (;;)
        {
            FMaterialCompileDiagnostic Diagnostic;
            const auto State = Geometry.GetProgramState(&Diagnostic);
            if (State==EMaterialPermutationState::Ready) break;
            if (State!=EMaterialPermutationState::Pending)
                throw std::runtime_error("material preparation failed " + Diagnostic.Section + " line "
                    + std::to_string(Diagnostic.Line) + " " + Diagnostic.Message);
            Renderer.GetMaterial()->PumpAsyncCompilations();
            Require(FClock::now()<Deadline,"shader preparation timeout");
            Pump();
        }
    }
};
} // namespace Maho::GraphicsValidation
