// Copyright (c) 2026 Maho Engine contributors.
#include "Metrics.h"

#include "IslandPipeline.h"

namespace Maho::GraphicsValidation
{
namespace
{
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
using FRenderer = TRenderFrameworkWithPolicy<FPolicy>;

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
    TIslandPipeline<TBlend,MaterialMotion> Pipeline(Scene,Options);
    auto& Source = Pipeline.Source;
    auto& Geometry = Pipeline.Geometry;
    FProbe Probe;
    TOutputRenderFeature<FOutputTraits> Output(FOutputConfig{.Encoding=EOutputEncoding::SRGB});
    FRenderer Renderer;
    Pipeline.Initialize(Renderer,Output,Options,Pool,[]{std::this_thread::yield();},Probe);
    Report.InitializeMs = Elapsed(Start);
    Report.Timings = Renderer.GetResolvedCaps().bUseGpuTimingsActive;
    Report.Async = Renderer.GetResolvedCaps().bAsyncComputeActive;
    auto& Device = Scene.Device;
    Report.Start = Device.GetCounters();
    Device.GetResourceInspectStats(Report.Loaded);

    GD::FResidencyLimits Exact{};
    unsigned NextSample = 0;
    float MaterialTime=0;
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
            Options.Temporal ? Temporal::Jitter(Sample) : FShaderFloat2{},Limits,MaterialTime};
        FFrame Row{};
        Row.Phase = Phase;
        Row.Camera = Camera.Name;
        Row.CameraId = Camera.Id;
        Row.Eye = Camera.Eye;
        Row.VP = Camera.VP;
        Row.Cut = Cut;
        Row.Jitter = Input.Jitter;
        Row.MaterialTime=Input.Time;
        Row.PreviousMaterialTime=Cut || Report.Frames.empty() ? Input.Time : Report.Frames.back().MaterialTime;
        const auto T = FClock::now();
        FRDGExecution Work;
        const bool DenyCold = Phase=="reject_cold", DenyResident = Phase=="reject_resident";
        const auto Bytes = Report.Frames.empty() ? UINT64_MAX : Exact.DeviceGeometryBytes + Exact.MaterialTextureBytes;
        std::array Grants{FRenderAllocation{.Feature=&Pipeline.Shadows,.WorkItems=Options.ShadowPageTarget},
                          FRenderAllocation{.Feature=&Geometry,.WorkItems=0,.Bytes=DenyCold ? 0 : Bytes-unsigned(DenyResident)}};
        FRHIResourceInspectStats BeforeCold{};
        if (DenyCold) Device.GetResourceInspectStats(BeforeCold);
        Work = Renderer.RenderFrame(Tasks,{.UserFrameData=&Input,.Budget={.Allocations=Grants}});
        Row.CpuMs = Elapsed(T);
        if (!Work) Source.CheckHistory(Report.Frames.empty() ? 0 : Report.Frames.back().Id);
        if (DenyCold || DenyResident)
        {
            Require(!Work && Grants[1].Usage.Rejected && !Renderer.GetBlackboard().Contains<FRenderViews>(),
                "resident byte cap must reject before admission");
            if (DenyCold)
            {
                Device.GetResourceInspectStats(Row.Memory);
                Require(BeforeCold.BufferCreates==Row.Memory.BufferCreates,
                    "zero geometry budget allocated cold buffers");
            }
            return FImage{};
        }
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
        Tasks.Wait(Work.Task);
        Require(Work.GetStatus()==ERDGSubmitStatus::Accepted,"graph submission");
        Row.SubmitMs = Elapsed(T);
        Source.CheckHistory(Work.GraphId);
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
        const auto& Bill = Grants[1].Usage;
        Require(Bill.GraphId==Work.GraphId && Bill.Bytes==Row.DeviceResidentBytes+Row.MaterialTextureBytes
            && Bill.Charged==Row.Upload && Bill.OverTarget==bool(Row.Upload) && !Bill.Rejected,
            "resident bytes and mandatory uploads disagree with geometry receipt");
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
    if (Options.ShadowPageTarget!=UINT32_MAX)
        static_cast<void>(Submit(Front,true,"reject_cold",false));
    const auto First = Submit(Front,true,"cold",true);
    const auto& Cold = Report.Frames.front();
    Require(Cold.DeviceResidentBytes && Cold.MaterialTextures==Scene.Images.size()
        && Cold.MaterialTextureBytes==Scene.Delivery.TextureBytes,"scene residency accounting");
    Exact = {Cold.DeviceResidentBytes,Cold.MaterialTextureBytes};
    Report.Capture(Options,Front.Name,First);
    if (Calibration) Report.Truth(Front.Name,Options,First,0);
    const auto Repeat = Submit(Front,false,"history",true);
    if (Options.CaptureHistory) Report.Capture(Options,"stationary",Repeat);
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
    const auto RejectWarm = [&]
    {
        const auto SavedTime = MaterialTime;
        static_cast<void>(Submit(Scene.Cameras.back(),true,"reject_resident",false));
        static_cast<void>(Submit(Scene.Cameras.back(),true,"reject_geometry",false));
        static_cast<void>(Submit(Scene.Cameras.back(),true,"reject_textures",false));
        if (MaterialMotion) MaterialTime=.75f;
        static_cast<void>(Submit(Scene.Cameras.back(),true,"reject",false));
        MaterialTime=SavedTime;
    };
    if (!Options.DeferRejections) RejectWarm();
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
    else
    {
        const auto Settled = Submit(Front,false,"result",true);
        if (Options.CaptureHistory) Report.Capture(Options,"settled",Settled);
        Report.Compare("steady",Options.Temporal ? "temporal" : "replay",Settled,First);
    }
    if (Options.DeferRejections) RejectWarm();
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
