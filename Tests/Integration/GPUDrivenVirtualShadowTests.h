// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// This adapter is the project policy connecting independent VSM and lighting
// providers. The consumer receives only immutable projection rows and RDG IDs.
struct FShadowProbe final : IRenderFeature
{
    std::unique_ptr<VirtualShadow::IVirtualShadowMap> Provider;
    VirtualShadow::FRequest Request;
    VirtualShadow::FStats Stats;
    VirtualShadow::FPage First{};
    FVirtualShadows Shadows;
    Sh::FVSMRequest Sampling;
    FLighting Light;
    std::uint32_t Rays = 0;
    unsigned ProjectionCount = 0;
    bool Recorded = false;

    std::string_view GetName() const noexcept override { return "Test.VirtualShadowMap"; }
    std::int32_t GetOrder() const noexcept override { return -1; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        std::string Error;
        if (VirtualShadow::Create(Ctx,{0,0},Error)) return false;
        Provider = VirtualShadow::Create(Ctx,{2,0},Error);
        if (!Provider) std::fprintf(stderr,"VSM initialization failed %s\n",Error.c_str());
        return bool(Provider);
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto* View = Ctx.Blackboard->Find<FView>();
        if (!View) return Ctx.RequestAbort();
        VirtualShadow::FResult Result;
        Recorded = Provider->Record(Ctx,Request,Result);
        if (!Recorded) return Ctx.RequestAbort();
        Ctx.Blackboard->Emplace<VirtualShadow::FResult>(Result);
        Stats = Result.Stats;
        First = Result.Pages.empty() ? VirtualShadow::FPage{} : Result.Pages.front();
        ProjectionCount = static_cast<unsigned>(Result.Shadows.Projections.size());
        if (Result.LocalProjection.size() != Request.LocalLights.size()
            || (!Result.LocalProjection.empty() && Result.LocalProjection[0] != Result.Shadows.SunLevels+1))
            return Ctx.RequestAbort();
        Shadows = Result.Shadows;
        Shadows.Filter.Rays = Rays;
        Shadows.Filter.RayNear = .01f;
        Shadows.Filter.LocalSourceRadius = .01f;
        Sampling.Prebuilt = &Shadows;
        Ctx.Blackboard->Emplace<Sh::TShadowRequests<Sh::FVSMTraits>>().Main = &Sampling;
        Light.bRequireShadows = true;
        View->Lighting = &Light;
    }
    void OnDetach(const FRenderContext&) noexcept override { Provider->Shutdown(); Provider.reset(); }
    void OnDeviceFault() noexcept override { Provider->OnDeviceFault(); Provider.reset(); }
};

// Compare the GPU mark reconstructed from a real depth image with the
// independently computed CPU receiver page and quadrant bit.
struct FShadowFeedback final : IRenderFeature
{
    FShadowProbe* Source = nullptr;
    bool Enabled = true, Recorded = false;
    FRHIBufferDesc Desc{20, ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,"Test.VSMFeedback"};
    FRHIBufferHandle Readback{};
    std::string_view GetName() const noexcept override { return "Test.VSMFeedback"; }
    std::int32_t GetOrder() const noexcept override { return 602; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        Readback = Ctx.RHI->CreateBuffer(Desc);
        return Readback.IsValid();
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override { Ctx.RHI->DestroyBuffer(Readback); Readback = {}; }
    void OnDeviceFault() noexcept override { Readback = {}; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        Recorded = false;
        if (!Enabled) return;
        const auto* Result = Ctx.Blackboard->Find<VirtualShadow::FResult>();
        const auto* Out = Ctx.Blackboard->Find<FRenderViews>();
        if (!Result || !Out) return Ctx.RequestAbort();
        if (Result->Pages.empty()) return;
        VirtualShadow::FFeedback Feedback;
        if (!Source->Provider->MarkDepth(Ctx,*Result,{Out->Main.SceneDepth.Texture,FVertexObjectData::Identity},Feedback))
            return Ctx.RequestAbort();
        const auto Src = Feedback.Records;
        const auto Dst = Ctx.Builder.ImportExternalBuffer(Desc.DebugName,Readback,Desc,ERHIBufferState::TransferDst);
        const auto Offset = Result->Pages[0].Address * 20ull;
        Recorded = Ctx.Builder.AddPass("Test.ReadVsmFeedback",[=](IRDGPassBuilder& Pass)->FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Src,ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Dst,ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Src),C.GetRHIBuffer(Dst),20,Offset);
            };
        },ERDGPassFlags::NeverCull);
        if (!Recorded) Ctx.RequestAbort();
    }
    void Check(IRHI& Rhi) const
    {
        if (!Enabled || !Source->Stats.Requested) return;
        EXPECT(Recorded);
        std::array<std::uint32_t,5> Data{};
        EXPECT(Rhi.ReadbackBuffer(Readback,std::as_writable_bytes(std::span(Data))));
        EXPECT(Data[0]==9);
        for (unsigned I=0; I<4; ++I)
            EXPECT((Data[I+1] & Source->First.Mask[I])==Source->First.Mask[I]);
    }
};

// Move the same Y-invariant depth field between a boundary row and
// an interior row. The former must use scalar clipmap lookup, while
// the latter can march four strata at a time. The entire inspected
// band (including the cone and filter footprint) fits inside one row.
// Compare final pixels through the public pipeline, with no shader switch.
void CheckDirectionalShadowPackets(FRun& Run)
{
    auto& Renderer=Run.Assets.Renderer;
    FLightingProbe Probe;
    EXPECT(Renderer.AttachExternalFeature(&Probe));
    struct FGuard
    {
        FRun& Host;
        FLightingProbe& Pass;
        FView Previous;
        ~FGuard()
        {
            Host.View=Previous;
            Host.ShadowInput.Reset();
            if (!Host.Assets.Renderer.DetachExternalFeature(&Pass)) Host.Assets.Renderer.Shutdown();
        }
    } Guard{Run,Probe,Run.View};
    Run.ShadowInput.Reset();
    Run.View={};
    Run.View.Scene=BuildScene(EScene::All);
    Run.View.Heights={&Run.Assets.HeightImage,1};
    Run.View.Sun={0,0,1,1};
    FLighting Light;
    Light.Camera={.18f,0,1.5f};
    Light.SunRadiance.fill(.5f);
    Light.bRequireShadows=true;
    Run.View.Lighting=&Light;

    constexpr unsigned Edge=Side/2+12, Stride=VirtualShadow::TableStride;
    constexpr float EdgeWorld=2.f*Edge/Side-1.f;
    constexpr unsigned Blocked=0xc8000000u, Sky=Blocked|1025u;
    std::array<FShadowProjection,2> Levels{};
    std::vector<std::uint32_t> Pages(2*Stride);
    FVirtualShadows Shadow{Levels,Pages,{},Probe.Pool,2,8.f};
    Shadow.Filter.RayNear=1.8f;
    Shadow.Filter.SourceAngle=10.f;
    Shadow.JitterPixels={-.25f,1.f/6.f};
    Run.ShadowInput.Prebuilt=&Shadow;

    const auto Compare=[&](unsigned Rays, unsigned Steps, unsigned LeftPage, unsigned RightPage)
    {
        Shadow.Filter.Rays=Rays;
        Shadow.Filter.Steps=Steps;
        const auto Read=[&](unsigned Row)
        {
            std::ranges::fill(Pages,0u);
            for (unsigned I=0; I<2; ++I)
            {
                auto& P=Levels[I];
                const unsigned Boundary=I ? 40u : 64u;
                auto& M=P.WorldToShadowUv;
                M=FVertexObjectData::Identity;
                M[0]=I ? 1.f/64 : 1.f/32;
                M[5]=I ? 1.f/512 : 1.f/256;
                // On the fine plane the blocker is .75, on the coarse
                // plane it is .375. Both represent the same 1.5 m gap.
                M[10]=I ? 1.f/16 : 1.f/8;
                M[14]=I ? .25f : .5f;
                if (!I && RightPage!=Sky) { M[10]=.25f; M[14]=.1875f; }
                M[12]=float(Boundary)/128-EdgeWorld*M[0];
                M[13]=(float(Row)+.5f)/128;
                auto& V=P.ShadowViewToClip;
                V=FVertexObjectData::Identity;
                V[0]=2*M[0]; V[5]=2*M[5]; V[10]=M[10]; V[14]=.5f;
                P.Meta={I*Stride,0,16384,2};
                P.LightParams={EdgeWorld,0,1.5f,8};
                P.Params[2]=float(I);
                for (unsigned X=Boundary-2; X<Boundary+2; ++X)
                    Pages[I*Stride+Row*128+X]=I ? (X<Boundary ? (Blocked|1u) : 0u)
                                                   : (X<Boundary ? LeftPage : RightPage);
            }
            const auto Graph=Run.Enqueue(Static,1,0);
            EXPECT(Renderer.WaitForSubmissions() && Graph.GetStatus()==ERDGSubmitStatus::Accepted);
            Run.Read(Graph.Slot);
            std::array<std::byte,16*20> Band{};
            unsigned Index=0;
            for (unsigned Y=Side/2-8; Y<Side/2+8; ++Y)
            for (unsigned X=Edge-10; X<Edge+10; ++X)
                Band[Index++]=Run.Pixels[(Y*Side+X)*4+1];
            return Band;
        };
        const auto Scalar=Read(0);
        EXPECT(Read(64)==Scalar);
        return Scalar;
    };
    const auto Hard=Compare(0,1,Blocked,Sky);
    EXPECT(Hard.front()==std::byte{} && std::to_integer<unsigned>(Hard[19])>10);
    EXPECT(Compare(8,12,Blocked,Sky)!=Hard);
    Compare(1,4,Blocked,Sky);
    Compare(3,7,Blocked,Sky); // unaligned step count
    Compare(5,8,Blocked,Sky);
    Compare(15,12,Blocked,Sky);
    Compare(16,32,Blocked,Sky);
    // A missing fine page, a redirect and a tile outside this two-page
    // atlas must all recover the same coarser blocker across the seam.
    const auto CoarseReference=Compare(8,12,0u,Sky);
    EXPECT(Compare(8,12,Blocked|(1u<<20),Sky)==CoarseReference);
    EXPECT(Compare(8,12,Blocked|2u,Sky)==CoarseReference);
    // The physical slit interrupts the lower layer without changing
    // the receiver, the upper layer or the sample sequence.
    const auto Closed=Compare(8,12,Blocked,Blocked|1u);
    EXPECT(Compare(8,12,Blocked,Blocked|1024u)!=Closed);
    EXPECT(Run.Assets.Device.GetCounters().ValidationErrors==0);
}

void TestVirtualShadows(FRun& Run)
{
    CheckDirectionalShadowPackets(Run);
    auto& Renderer = Run.Assets.Renderer;
    auto& Device = Run.Assets.Device;
    FShadowProbe Probe;
    EXPECT(Renderer.AttachExternalFeature(&Probe));
    struct FGuard
    {
        FRun& Host;
        FShadowProbe& Pass;
        FView Previous;
        ~FGuard()
        {
            Host.View = Previous;
            if (!Host.Assets.Renderer.DetachExternalFeature(&Pass)) Host.Assets.Renderer.Shutdown();
        }
    } Guard{Run,Probe,Run.View};
    FShadowFeedback Feedback;
    Feedback.Source = &Probe;
    EXPECT(Renderer.AttachExternalFeature(&Feedback));
    struct FFeedbackGuard
    {
        FRenderer& Renderer;
        FShadowFeedback& Pass;
        ~FFeedbackGuard()
        {
            if (!Renderer.DetachExternalFeature(&Pass)) Renderer.Shutdown();
        }
    } FeedbackGuard{Renderer,Feedback};
    Run.View = {};
    Run.View.Scene = BuildScene(EScene::All);
    Run.View.Heights = {&Run.Assets.HeightImage,1};
    Run.View.Sun = {0,0,1,1};
    Probe.Light.Camera = {.18f,0,1.5f};
    Probe.Light.SunRadiance.fill(.5f);

    using FPoint = FShaderFloat3;
    constexpr std::array<FPoint,6> Blocker{{
        {-.5f,-.5f,.75f}, {.5f,-.5f,.75f}, {-.5f,.5f,.75f},
        {-.5f,.5f,.75f}, {.5f,-.5f,.75f}, {.5f,.5f,.75f}}};
    VirtualShadow::FDirectional Sun;
    Sun.Levels = 3;
    Sun.DepthScale = 2;
    constexpr unsigned X = static_cast<unsigned>(.59f*Side);
    VirtualShadow::FReceiver Receiver;
    Receiver.Position = {(2.f*X+1)/Side-1,1.f/Side,.5f};
    auto& Request = Probe.Request;
    Request.Sun = &Sun;
    Request.Revision = 1;
    Request.Receivers = {&Receiver,1};

    const auto Measure = [&]
    {
        const auto Before = Device.GetCounters();
        const auto Result = Run.Enqueue(Static,1,0);
        EXPECT(Renderer.WaitForSubmissions() && Result.GetStatus()==ERDGSubmitStatus::Accepted);
        EXPECT(Device.GetCounters().Readbacks == Before.Readbacks
            && Device.GetCounters().BlockingUploads == Before.BlockingUploads);
        Run.Read(Result.Slot);
        Feedback.Check(Device);
        EXPECT(Device.GetCounters().ValidationErrors == 0);
        return std::to_integer<int>(Run.Pixels[(Side/2 * Side + X)*4+1]);
    };
    const auto Reject = [&](bool Declared)
    {
        Probe.Recorded = false;
        const auto Frame = Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(Frame).Frame == Frame);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}));
        EXPECT(Probe.Recorded == Declared);
    };

    // Only the owner can abort or execute a declaration. A rejected
    // contender must leave both graphs and the current reservation intact.
    auto& Rdg = *Renderer.GetRDG();
    const auto Declare = [&](FRDGBuilder& Graph)
    {
        const FRenderFrameContext Ctx{Graph.View(),Rdg.Pipelines(),nullptr,&Renderer.GetResolvedCaps()};
        VirtualShadow::FResult Result;
        return Probe.Provider->Record(Ctx,Request,Result);
    };
    {
        FRDGBuilder A(Rdg), B(Rdg);
        EXPECT(Declare(A));
        EXPECT(!Declare(B) && !Declare(A));
        EXPECT(!Declare(B) && !A.HasBuildError() && !B.HasBuildError());
        A.Abort();
        EXPECT(Declare(B) && !Declare(B));
        // Destruction aborts B without an execution object.
    }
    const auto RejectWrites = [&]
    {
        const auto Frame = Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(Frame).Frame==Frame);
        FRDGBuilder Rejected(Rdg);
        EXPECT(Declare(Rejected));
        EXPECT(Rejected.OnSlotReady([] { return false; }));
        EXPECT(!Rejected.Execute(Run.Tasks));
        FRDGBuilder Fault(Rdg);
        EXPECT(Declare(Fault));
        EXPECT(Fault.AddPass("Test.VSM.RecordingFault",[](IRDGPassBuilder&) -> FRDGExecuteFn
        {
            return [](const FRDGPassContext&) { throw std::runtime_error("injected VSM recording fault"); };
        },ERDGPassFlags::NeverCull));
        const auto Failed=Fault.Execute(Run.Tasks);
        EXPECT(Failed && !Rdg.WaitForSubmissions() && Failed.GetStatus()==ERDGSubmitStatus::Failed);
        EXPECT(Failed.GetFailure().Stage==ERDGFailureStage::Recording);
        EXPECT(Failed.GetSubmitResult().Status==ERHISubmitStatus::NotSubmitted);
        FRDGBuilder Next(Rdg);
        EXPECT(Declare(Next) && !Declare(Next));
    };
    RejectWrites();

    const auto Bright = Measure();
    EXPECT(Bright>4 && Probe.ProjectionCount==3 && Probe.Stats.Drawn==1);
    EXPECT(Probe.First.Address < 16384 && Probe.First.Mip==0);
    EXPECT(std::ranges::any_of(Probe.First.Mask,[](auto V) { return V!=0; }));
    Request.Casters = Blocker;
    ++Request.Revision;
    EXPECT(Measure()==0 && Probe.Stats.Drawn==1);
    const auto Address = Probe.First.Address;
    const auto Tile = Probe.First.Entry & 0xfffffu;
    EXPECT(Measure()==0 && Probe.Stats.Drawn==0 && Probe.Stats.Reused==1);
    // Reject three competing plans that would remove the blocker. The old
    // accepted mapping and physical tile must both survive with no redraw.
    Request.Casters = {};
    ++Request.Revision;
    RejectWrites();
    Request.Casters = Blocker;
    --Request.Revision;
    EXPECT(Measure()==0 && Probe.Stats.Drawn==0 && Probe.Stats.Reused==1);
    EXPECT(Tile==(Probe.First.Entry & 0xfffffu));
    Sun.Origin[0] += .125f; // one page in the second light-space axis
    EXPECT(Measure()==0 && Probe.Stats.Reused==1 && Address != Probe.First.Address);
    EXPECT(Tile == (Probe.First.Entry&0xfffffu));
    Probe.Rays=3;
    EXPECT(Measure()==0);
    Probe.Rays=0;

    const VirtualShadow::FBounds Edited{{-.5f,-.5f,.7f},{.5f,.5f,.8f}};
    Request.Invalidate = {&Edited,1};
    Request.Casters = {};
    EXPECT(Measure()==Bright && Probe.Stats.Invalidated==1 && Probe.Stats.Drawn==1);
    Request.Invalidate = {};
    Request.Dilation=1; // 3x3 request cannot fit 2x2 pages
    Reject(false);
    Request.Dilation=0;
    EXPECT(Measure()==Bright && Probe.Stats.Reused==1);
    const float NearDepth=.75f;
    const VirtualShadow::FDepthLevel Hzb{{&NearDepth,1},1,1};
    Receiver.ScreenRect={0,0,1,1};
    Receiver.NearestDepth=.5f;
    Request.Occlusion={&Hzb,1};
    EXPECT(Measure()==Bright && Probe.Stats.Occluded==1 && Probe.Stats.Requested==0);
    Request.Occlusion={};
    Request.Casters=Blocker;
    ++Request.Revision;
    auto& Counts = *Run.Assets.Probe;
    Counts.Reject = FCountProbe::EReject::AfterUpload;
    Reject(true);
    Counts.Reject = FCountProbe::EReject::None;
    EXPECT(Measure()==0 && Probe.Stats.Drawn==1 && !Probe.Stats.Reused);

    // A light on positive Z shadows through its -Z face, far from face 0.
    // Enable the receiver mask so that lighting must use a nonzero mip.
    VirtualShadow::FLocal Local;
    Local.Position = Probe.Light.Camera;
    Local.Radius=3;
    FLocalLight Light;
    Light.Position=Local.Position;
    Light.Radius=Local.Radius;
    Light.Radiance.fill(.5f);
    Light.ShadowProjection=1;
    Probe.Light.Lights={&Light,1};
    Request.Sun=nullptr;
    Request.LocalLights={&Local,1};
    Run.View.Sun[3]=0;
    EXPECT(Measure()==0 && Probe.ProjectionCount==6);
    EXPECT(Probe.First.Address/VirtualShadow::TableStride==5 && Probe.First.Mip==4);
    // Keep the source disk away from the page boundary at the light axis.
    // This fixture deliberately requests just the receiver's single page.
    Local.Position={.14f,-.04f,1.5f};
    Light.Position=Local.Position;
    Probe.Rays=4;
    EXPECT(Measure()==0); // area emitter behind the same blocker
    Local.Type = VirtualShadow::ELocal::Spot;
    Light.Type = ELocalLight::Spot;
    EXPECT(Measure()==0 && Probe.ProjectionCount==1 && Probe.First.Mip>0);
    Probe.Rays=0;
    EXPECT(Measure()==0);
    Request.ReceiverMasks=false;
    EXPECT(Measure()==0 && Probe.First.Mip==0);
    Request.Casters={};
    ++Request.Revision;
    EXPECT(Measure()>4);
    Probe.Light.Lights={};
    Request.LocalLights={};
    Request.Sun=&Sun;
    Run.View.Sun[3]=1;
    Request.ReceiverMasks=true;
    Request.Casters=Blocker;
    ++Request.Revision;
    Feedback.Enabled = false;
    const auto Center = Receiver.Position;
    unsigned Evictions=0;
    for (unsigned I=0; I<20; ++I)
    {
        Receiver.Position[0] = .125f*float(I);
        Measure();
        Evictions += Probe.Stats.Evicted;
        EXPECT(Probe.Stats.Resident<=4 && Probe.Stats.Drawn==1);
    }
    Receiver.Position=Center;
    EXPECT(Evictions>=16 && Measure()==0 && Probe.Stats.Drawn==1);

    // Dynamic casters across graphs in flight. Neither waits nor readbacks
    // enter any pass. The test captures the final graph after submission.
    Request.Revision=0;
    constexpr unsigned Warmup=72, Frames=64;
    const auto Enqueue = [&] { return Run.Enqueue(Static,1,0); };
    for (unsigned I=0; I<Warmup; ++I) Enqueue();
    EXPECT(Renderer.WaitForSubmissions());
    FRHIResourceInspectStats Before{}, After{};
    Device.GetResourceInspectStats(Before);
    const auto Initial=Renderer.GetRDG()->GetTransientStats();
    const auto Counters=Device.GetCounters();
    std::array<FRDGExecution,Frames> Graphs;
    const auto Start=std::chrono::steady_clock::now();
    for (unsigned I=0; I<Frames; ++I) Graphs[I]=Enqueue();
    EXPECT(Renderer.WaitForSubmissions());
    const auto Us=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-Start).count()/Frames;
    Device.GetResourceInspectStats(After);
    const auto Final=Renderer.GetRDG()->GetTransientStats();
    Run.CheckSteady("vsm",Before,After,Initial,Final,Counters,Graphs);
    Run.Read(Graphs.back().Slot);
    EXPECT(Run.Pixels[(Side/2*Side+X)*4+1]==std::byte{});
    EXPECT(Device.GetCounters().ValidationErrors==0);
    std::printf("GPUDriven vsm sun=%d point_face=5 mip=4 evictions=%u graphs=%u cpu_submit_avg_us=%.2f\n",
                Bright,Evictions,Frames,Us);
}
