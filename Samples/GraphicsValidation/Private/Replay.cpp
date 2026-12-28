// Copyright (c) 2026 Maho Engine contributors.
#include "Metrics.h"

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
namespace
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

struct FPolicy : TExtendRenderPolicy<TRenderTraits<ERenderProfile::GPUDriven>,RenderPolicyMixins::THeadlessSurface>
{
    static constexpr bool bRequireBindless = true;
    static constexpr bool bRequireMultiDrawIndirect = true;
    static constexpr bool bUseGpuTimings = true;
    static constexpr bool bHasInlineFrameHooks = true;
    static void OnAfterRecordInline(FRenderFrameContext& Context)
    {
        // Exercise cancellation after the shadow request and history writers
        // have been declared. No CPU submission or history swap is allowed.
        const auto& Shot = *static_cast<const FShot*>(Context.UserFrameData);
        if (Shot.Reject)
        {
            Shot.RejectReached = true;
            Context.RequestAbort();
        }
    }
};
using FRenderer = TRenderFramework<ERenderProfile::GPUDriven,FPolicy>;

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
            Casters = GD::CreateVirtualCasters(*Context.RHI,{*Scene.Geometry,Scene.Materials,4u},Error,{},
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
        View.VisibilityMask = 3;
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
        const auto* Request = Shadow::FVSMTraits::Prepare(Ctx.Builder,ShadowView,*Casters,*Provider,
            Shadow::FVSMSettings{.CameraCut=Shot.Cut});
        if (!Request) return Ctx.RequestAbort();
        Ctx.Blackboard->Emplace<Shadow::TShadowRequests<Shadow::FVSMTraits>>().Main = Request;
    }

    void Discard(std::uint64_t Previous)
    {
        if (!Options.Temporal) return;
        Reprojection.Discard();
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
    explicit FDevice(const FWorkerPool& Pool)
    {
        Require(RHI && !RHI->IsInitialized(),"exclusive RHI unavailable");
        FRHIInitDesc Desc{};
        Desc.ParallelWorkerSlots = Pool.GetParallelSlotCount();
        Desc.FramesInFlight = 2;
        Require(RHI->Initialize(std::move(Desc)),"device initialization");
    }
    ~FDevice() { RHI->ShutdownDevice(); }
};

struct FProbeTraits
{
    static constexpr std::string_view Name = "Replay.ShadowProbe";
    static constexpr int Order = 740;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
};

// Only diagnostic graphs perform the copy. The following synchronous color
// readback retires preceding graphics work before the host reads this buffer.
class FProbe final : public TRenderFeatureBase<FProbeTraits>
{
    FRHIBufferDesc Desc{sizeof(FFrame::VSM),ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,"Replay.ShadowProbe"};
public:
    FRHIBufferHandle Buffer{};
    bool OnAttach(const FRenderContext& Ctx) override
    {
        Buffer = Ctx.RHI->CreateBuffer(Desc);
        return Buffer.IsValid();
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Buffer.IsValid()) Ctx.RHI->DestroyBuffer(std::exchange(Buffer,{}));
    }
    void OnDeviceFault() noexcept override { Buffer={}; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Input=static_cast<const FShot*>(Ctx.UserFrameData);
        if (!Input || !Input->Inspect) return;
        const auto* Feedback = Ctx.Blackboard->Find<Shadow::FVSMFeedback>();
        if (!Feedback) return Ctx.RequestAbort();
        const auto Src=Feedback->Main.Counters;
        const auto Dst=Ctx.Builder.ImportExternalBuffer(Desc.DebugName,Buffer,Desc,ERHIBufferState::TransferDst);
        if (!Dst.IsValid() || !Ctx.Builder.AddPass("Replay.ShadowProbe",[=](IRDGPassBuilder& Pass)->FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Src,ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Dst,ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Src),C.GetRHIBuffer(Dst),sizeof(FFrame::VSM));
            };
        },ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
};

// Timings arrive with a later graph and may be incomplete when the capture
// exceeds the query budget. Only match an entire set by its originating ID.
void CollectTimings(FReport& Report, const FRenderer& Renderer)
{
    // The framework takes its snapshot before asynchronous recording ends.
    // We already observed admission, so the recycled slot's readback task
    // has run. Query the completed result directly without a new wait.
    std::vector<FRDGPassGpuTiming> Times;
    if (!Renderer.GetRDG()->GetLastGraphGpuTimings(Times) || Times.empty()) return;
    auto It = std::ranges::find(Report.Frames,Times.front().GraphId,&FFrame::Id);
    if (It==Report.Frames.end() || It->Samples || It->Stats.TimedPassCount!=Times.size()) return;
    // A device can return every scheduled interval while only timing a
    // prefix of the graphics passes. Do not report a partial sum as a graph.
    if (It->Stats.AsyncComputePassCount > It->Stats.ExecutedPassCount
        || It->Stats.ExecutedPassCount-It->Stats.AsyncComputePassCount != Times.size()) return;
    for (const auto& Sample : Times)
    {
        Require(Sample.GraphId==It->Id && std::isfinite(Sample.DurationMs) && Sample.DurationMs>=0, "GPU sample");
        It->GpuMs += Sample.DurationMs;
        if (Sample.PassName.starts_with("VSM.")) It->ShadowMs += Sample.DurationMs;
        if (Sample.PassName=="VSM.BinCasters") It->ShadowBinMs = Sample.DurationMs;
        if (Sample.PassName=="VSM.PhysicalPageRaster") It->ShadowRasterMs = Sample.DurationMs;
        ++It->Samples;
    }
}

template<class TBlend, bool MaterialMotion=false>
bool Run(const FOptions& Options, FScene& Scene, const FWorkerPool& Pool, FTaskSystem& Tasks, FReport& Report)
{
    const bool Calibration = Options.Scene.empty();
    const auto Start = FClock::now();
    FSource Source(Scene,Options);
    FProbe Probe;
    GD::TGeometryRenderFeature<GD::TGeometryTraits<TBlend,true,MaterialMotion>> Geometry(Scene.Materials);
    FVisibility Select;
    FRaster Raster;
    HZB::THZBRenderFeature<HZB::FComputeTraits> Depth;
    TGraphRenderFeature<GD::FRetestTraits> Retest;
    FShadows::TProducer<Shadow::FVSMTraits> Shadows;
    GD::TGIRenderFeature<FIndirect> GI;
    GD::TLightCullingRenderFeature<FLights> Lights;
    GD::TLightingRenderFeature<FLighting> Lighting;
    Translucency::TRenderFeature<TBlend> Transparent;
    const FPostProcessConfig Grade = Calibration ? FPostProcessConfig{EToneMapping::Clamp}
        : FPostProcessConfig{EToneMapping::ACES,-.5f,.08f,1.f};
    TPostProcessRenderFeature<FDesktopPostProcessTraits> Post(Grade);
    TOutputRenderFeature<FOutputTraits> Output(FOutputConfig{.Encoding=EOutputEncoding::SRGB});
    Temporal::TTemporalRenderFeature<Temporal::FTemporalTraits> TemporalResolve;
    FRenderer Renderer;
    const auto Wire = [&](auto&... Optional)
    {
        return Renderer.AssemblePipeline(Source,Geometry,Select,Raster,Depth,Retest,Shadows,GI,Lights,
            Lighting,Transparent,Optional...,Probe,Post,Output);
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
        std::this_thread::yield();
    }
    Report.InitializeMs = Elapsed(Start);
    Report.Timings = Renderer.GetResolvedCaps().bUseGpuTimingsActive;
    Report.Async = Renderer.GetResolvedCaps().bAsyncComputeActive;
    auto& Device = Scene.Device;
    Report.Start = Device.GetCounters();
    Device.GetResourceInspectStats(Report.Loaded);

    GD::FResidencyLimits Exact{};
    unsigned NextSample = 0;
    float AcceptedTime=0, MaterialTime=0;
    const auto Submit = [&](const FCamera& Camera, bool Cut, std::string_view Phase, bool Inspect)
    {
        const auto Number = Tasks.Frame()+1;
        Require(Tasks.Advance(Number).Frame==Number,"task advance");
        const auto Sample = Cut ? 0u : NextSample;
        auto Limits = Exact;
        const bool DenyGeometry = Phase=="reject_geometry", DenyTextures = Phase=="reject_textures";
        if (DenyGeometry) --Limits.DeviceGeometryBytes;
        if (DenyTextures) --Limits.MaterialTextureBytes;
        const FShot Input{Camera,Cut,Phase=="reject",Inspect,
            Options.Temporal ? Temporal::Jitter(Sample) : FShaderFloat2{},Limits,MaterialTime,Cut ? MaterialTime : AcceptedTime};
        FFrame Row{};
        Row.Phase = Phase;
        Row.Camera = Camera.Name;
        Row.CameraId = Camera.Id;
        Row.Eye = Camera.Eye;
        Row.VP = Camera.VP;
        Row.Cut = Cut;
        Row.Jitter = Input.Jitter;
        Row.MaterialTime=Input.Time;
        Row.PreviousMaterialTime=Input.PreviousTime;
        const auto T = FClock::now();
        FRDGExecution Work;
        try { Work = Renderer.RenderFrame(Tasks,{.UserFrameData=&Input}); }
        catch (...)
        {
            Source.Discard(Report.Frames.empty() ? 0 : Report.Frames.back().Id);
            throw;
        }
        Row.CpuMs = Elapsed(T);
        if (!Work) Source.Discard(Report.Frames.empty() ? 0 : Report.Frames.back().Id);
        if (DenyGeometry || DenyTextures)
        {
            Require(!Work && !Renderer.GetBlackboard().Contains<FRenderViews>()
                && Renderer.GetLastError().find(Geometry.GetName())!=std::string_view::npos,
                "over-budget graph was accepted or failed for the wrong reason");
            Report.GeometryRejected |= DenyGeometry;
            Report.TexturesRejected |= DenyTextures;
            return FImage{};
        }
        if (Input.Reject)
        {
            Require(Input.RejectReached && !Work && !Renderer.GetBlackboard().Contains<FRenderViews>(), "aborted submission published");
            Report.Rejected = true;
            return FImage{};
        }
        if (!Work) throw std::runtime_error("render " + std::string(Renderer.GetLastError()));
        Geometry.Observe(Work);
        Require(Renderer.WaitForSubmissions() && Work.GetStatus()==ERDGSubmitStatus::Accepted,"graph submission");
        Row.SubmitMs = Elapsed(T);
        Source.Accept(Work);
        AcceptedTime=Input.Time;
        NextSample = Sample+1;
        Row.Id = Work.GraphId;
        Row.Stats = Renderer.GetLastCompileStats();
        const auto& Board = Renderer.GetBlackboard();
        if (Options.Temporal)
        {
            const auto* Result = Board.Find<Temporal::FResult>();
            Require(Result && Result->Main.HistoryUsed==!Cut && Result->Main.Color.IsValid(),"history selection");
            Row.HistoryUsed = Result->Main.HistoryUsed;
            Row.VelocityUsed = Result->Main.VelocityUsed;
            Require(Row.VelocityUsed == (MaterialMotion && !Cut),"unexpected object motion input");
        }
        const auto* Views = Board.Find<FRenderViews>();
        const auto* Main = Board.Find<GD::FOutput>();
        Require(Main && Views && Views->Main.SceneDepth.Texture.IsValid() && Views->Main.SceneColor.Texture.IsValid()
            && Views->Main.DisplayColor.Texture.IsValid() && Views->Main.OutputColor.Texture.IsValid()
            && Views->Main.OutputColor.Encoding==EOutputEncoding::SRGB && Main->Pyramid.IsValid()
            && Main->Visibility.Ids.IsValid() && Main->HierarchyMask.IsValid(), "missing graph outputs");
        Row.Upload = Main->Uploads.ResidentUploadBytes;
        Row.Copies = Main->Uploads.DeviceCopyBytes;
        Row.DeviceResidentBytes = Main->Uploads.DeviceResidentBytes;
        Row.MaterialTextureBytes = Main->Uploads.MaterialTextureBytes;
        Row.MaterialTextures = Main->Uploads.MaterialTextures;
        Device.GetResourceInspectStats(Row.Memory);
        FImage Image;
        if (Inspect)
        {
            const auto Before = FClock::now();
            FCount W{},H{};
            Require(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color",Work.Slot,W,H,Image)
                && W==Options.Width && H==Options.Height && Image.size()==std::size_t{W}*H*4,"output readback");
            Require(Device.ReadbackBuffer(Probe.Buffer,std::as_writable_bytes(std::span(Row.VSM))),"shadow probe");
            Row.Captured = true;
            Row.ReadbackMs = Elapsed(Before);
        }
        Report.Frames.push_back(std::move(Row));
        CollectTimings(Report,Renderer);
        return Image;
    };

    const auto& Front = Scene.Cameras.front();
    const auto First = Submit(Front,true,"cold",true);
    const auto& Cold = Report.Frames.front();
    Require(Cold.DeviceResidentBytes && Cold.MaterialTextures==Scene.Images.size()
        && Cold.MaterialTextureBytes==Scene.Delivery.TextureBytes,"scene residency accounting");
    Exact = {Cold.DeviceResidentBytes,Cold.MaterialTextureBytes};
    Report.Capture(Options,Front.Name,First);
    if (Calibration) Report.Truth(Front.Name,Options,First,0);
    const auto Repeat = Submit(Front,false,"history",true);
    Report.Compare("stationary",Options.Temporal ? "temporal" : "replay",Repeat,First);
    FImage Cut;
    for (std::size_t I=1; I<Scene.Cameras.size(); ++I)
    {
        const auto& Camera = Scene.Cameras[I];
        Cut = Submit(Camera,true,"cut",true);
        Report.Capture(Options,Camera.Name,Cut);
        if (Calibration) Report.Truth(Camera.Name,Options,Cut,Camera.Eye[0]);
    }
    Report.Compare("last_cut","cut",Cut,First);
    // Rotate every slot used by fixed cameras before deliberately rejecting
    // graphs. Rejection must not be relied upon to publish a timing sample.
    for (FCount I=1; I<Device.GetFramesInFlight(); ++I)
        static_cast<void>(Submit(Scene.Cameras.back(),false,"cut_history",false));
    const auto Back = Submit(Front,true,"return",true);
    Report.Compare("return","replay",Back,First);
    // Reject a warmed packet on each budget independently. No accepted
    // history or sample index may advance until the exact limits are restored.
    static_cast<void>(Submit(Scene.Cameras.back(),true,"reject_geometry",false));
    static_cast<void>(Submit(Scene.Cameras.back(),true,"reject_textures",false));
    if (MaterialMotion) MaterialTime=.75f;
    static_cast<void>(Submit(Scene.Cameras.back(),true,"reject",false));
    MaterialTime=0;
    const auto Recovery = Submit(Front,false,"recovery",true);
    Report.Compare("recovery","replay",Recovery,Repeat);

    if (MaterialMotion)
    {
        // Hard cuts use identical jitter. Only material time may change.
        MaterialTime=.75f;
        auto Offset = Submit(Front,true,"deformed",true);
        Report.Capture(Options,"deformed",Offset);
        Report.Compare("silhouette_change","deformed",Offset,First);
        MaterialTime=0;
        auto Restored = Submit(Front,true,"restored",true);
        Report.Compare("silhouette_restore","replay",Restored,First);
    }
    auto Previous = Recovery;
    for (unsigned I=1; I<=8; ++I)
    {
        if (Options.AnimateMaterials) MaterialTime=float(I)/60.f;
        const auto Camera = Front.Translated(float(I)*(Calibration ? 2.f/Options.Width : .0025f));
        auto Now = Submit(Camera,false,"motion",true);
        const auto Key = "motion_"+std::to_string(I);
        Report.Compare(Key,"motion",Now,Previous);
        if (I==4 || I==8) Report.Capture(Options,Key,Now);
        if (Calibration) Report.Truth(Key,Options,Now,Camera.Eye[0]);
        Previous = std::move(Now);
    }
    Report.Compare("motion_end","moved",Previous,First);
    const auto Advance = [&]
    {
        if (Options.AnimateMaterials) MaterialTime += 1.f/60.f;
    };
    for (unsigned I=0; I<6; ++I) { Advance(); static_cast<void>(Submit(Front,I==0,"warmup",false)); }
    // Allow an entire documented 64-graph pool retirement cycle. Report
    // the cut-only allocations aging out, and reject new allocations here.
    for (unsigned I=0; I<66; ++I) { Advance(); static_cast<void>(Submit(Front,false,"retire",false)); }
    const auto Counts = Device.GetCounters();
    for (unsigned I=0; I<Options.Frames; ++I) { Advance(); static_cast<void>(Submit(Front,false,"steady",false)); }
    Require(Device.GetCounters().Readbacks==Counts.Readbacks,"unexpected steady-state readback");
    if (Options.AnimateMaterials)
    {
        Report.Capture(Options,"animated",Submit(Front,false,"result",true));
        MaterialTime=0;
        Report.Compare("after_animation","replay",Submit(Front,true,"reset",true),First);
    }
    else Report.Compare("steady",Options.Temporal ? "temporal" : "replay",Submit(Front,false,"result",true),First);
    Renderer.Shutdown();
    Report.End = Device.GetCounters();
    return Report.Write(Options,Scene);
}
} // namespace

bool Replay(const FOptions& Options, const FWorkerPool& Pool, FTaskSystem& Tasks)
{
    Require(Options.Width>=192 && Options.Height>=128 && Options.Width<=4096 && Options.Height<=2730
        && Options.Width*2==Options.Height*3 && Options.Frames>=4 && Options.Frames<=2048,"dimensions or frame count");
    Require(Options.ShadowPool>=8 && Options.ShadowPool<=64,"invalid shadow page pool");
    Require(!Options.IsleSky || (!Options.Scene.empty() && Options.LinearReference.empty()),
        "island background requires the island scene without a legacy linear reference");
    Require(!Options.AnimateMaterials || Options.IsleMaterials, "animation requires --isle-materials");
    Require(!Options.IsleMaterials || (!Options.Scene.empty() && Options.Temporal
        && !Options.SortedAlpha && Options.LinearReference.empty()), "island material test requires --scene --temporal and OIT");
    Require(!Options.Output.empty(),"empty report directory");
    std::filesystem::create_directories(Options.Output);
    const auto Sources = {Options.Scene,Options.Reference,Options.LinearReference};
    for (const auto& Input : Sources)
        Require(Input.empty() || !std::filesystem::exists(Input) || !std::filesystem::equivalent(Options.Output,Input),
            "input and report directories must differ");
    FReport::Begin(Options);
    for (const auto& Input : Sources)
        Require(Input.empty() || std::filesystem::is_directory(Input),"missing input directory");
    FReport Report;
    FDevice Device(Pool);
    FScene Scene(*Device.RHI);
    const auto Start = FClock::now();
    Scene.Load(Options);
    Report.ImportMs = Elapsed(Start);
    std::printf("SceneReplay sections=%u cameras=%zu import=%.2fms\n",Scene.Delivery.Rows,Scene.Cameras.size(),Report.ImportMs);
    if (Options.IsleMaterials) return Run<Translucency::FWeightedOITTraits,true>(Options,Scene,Pool,Tasks,Report);
    if (Options.SortedAlpha) return Run<Translucency::FAlphaTraits>(Options,Scene,Pool,Tasks,Report);
    return Run<Translucency::FWeightedOITTraits>(Options,Scene,Pool,Tasks,Report);
}
} // namespace Maho::GraphicsValidation
