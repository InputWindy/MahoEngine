// Adapted from Maho2 SurfaceCache (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
// Included in GPUDrivenTests.cpp after FRun.
namespace SC = Maho::SurfaceCache;
struct FCardProducerTraits
{
    static constexpr std::string_view Name = "Test.SurfaceCache";
    static constexpr int Order = -12;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{.ShaderCompiler = true};
};
struct FCardProducer final : TRenderFeatureBase<FCardProducerTraits>
{
    std::unique_ptr<SC::ISurfaceCache> Cache=SC::CreateSurfaceCache();
    SC::FCapture Capture;
    SC::FSky Sky;
    SC::FRequest Request;
    SC::FOutput Output;
    SC::FAtlas Atlas;
    bool AbortAfterRecord=false;
    const FHeightTexture* Shadow=nullptr;
    FRDGTextureHandle PreviousDepth{};
    bool Transient=false;
    bool InvalidInputRejected=false;
    bool OnAttach(const FRenderContext& Ctx) override
    {
        std::string Error;
        if (!Cache->Initialize(Ctx,Error))
        {
            std::fprintf(stderr,"SurfaceCache shader compilation failed: %s\n",Error.c_str());
            return false;
        }
        Atlas.Descs=SC::Describe(Capture.Edge,Sky.Edge);
        try
        {
            for (unsigned I=0;I<Atlas.Descs.size();++I)
            {
                Atlas.Textures[I]=Ctx.RHI->CreateTexture(Atlas.Descs[I]);
                if (!Atlas.Textures[I].IsValid()) { OnDetach(Ctx); return false; }
            }
        }
        catch (...) { OnDetach(Ctx); throw; }
        return true;
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        Cache->Reset();
        for (const auto T : Atlas.Textures) if (T.IsValid()) Ctx.RHI->DestroyTexture(T);
        Atlas.Textures={};
    }
    void OnDeviceFault() noexcept override { Cache->Reset(); Atlas.Textures={}; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (!Request.Capture) { Cache->Reset(); Output={}; return; }
        auto Current=Request;
        if (Shadow)
        {
            if (!Current.SunDepth.IsValid())
                Current.SunDepth=Ctx.Builder.ImportExternalTexture("Test.SunDepth",Shadow->Texture,Shadow->Desc);
            PreviousDepth=Current.SunDepth;
            Current.WorldToShadowUv=FVertexObjectData::Identity;
            Current.WorldToShadowUv[0]=Current.WorldToShadowUv[5]=.5f;
            Current.WorldToShadowUv[12]=Current.WorldToShadowUv[13]=.5f;
        }
        if (!Transient) Current.Resident=&Atlas;
        if (!InvalidInputRejected)
        {
            auto Bad=Current;
            Bad.Blend=-1;
            SC::FOutput Discard;
            InvalidInputRejected=!Cache->Record(Ctx,Bad,Discard) && !Ctx.Builder.HasBuildError();
            Bad=Current;
            Bad.Capture=std::shared_ptr<const SC::FCapture>(std::shared_ptr<void>{},Current.Capture.get());
            InvalidInputRejected&=!Cache->Record(Ctx,Bad,Discard) && !Ctx.Builder.HasBuildError();
            Bad=Current;
            Bad.Sky=std::shared_ptr<const SC::FSky>(std::shared_ptr<void>{},Current.Sky.get());
            InvalidInputRejected&=!Cache->Record(Ctx,Bad,Discard) && !Ctx.Builder.HasBuildError();
            constexpr std::array Overflow{SC::FFeedback{0,UINT32_MAX},SC::FFeedback{0,1}};
            Bad=Current;
            Bad.Feedback=Overflow;
            Bad.FeedbackSource=Current.Capture;
            InvalidInputRejected&=!Cache->Record(Ctx,Bad,Discard) && !Ctx.Builder.HasBuildError();
        }
        if (!Cache->Record(Ctx,Current,Output)) return Ctx.RequestAbort();
        if (AbortAfterRecord) return Ctx.RequestAbort();
        if (Transient)
        {
            // Independent transient views cannot write each other's pixels.
            SC::FOutput Other;
            if (!Cache->Record(Ctx,Current,Other)) return Ctx.RequestAbort();
            for (std::size_t I=0;I<Other.Images.size();++I)
                if (Other.Images[I]==Output.Images[I]) return Ctx.RequestAbort();
        }
    }
};

struct FScreenCheck final : IRenderFeature
{
    std::unique_ptr<SC::IScreenSpace> Screen=SC::CreateScreenSpace();
    FRHIBufferDesc Desc{40,ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,"Test.Probes"};
    FRHIBufferHandle Readback{};
    std::string_view GetName() const noexcept override { return "Test.ScreenSpace"; }
    std::int32_t GetOrder() const noexcept override { return 605; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        std::string Error;
        if (!Screen->Initialize(Ctx,Error))
        {
            std::fprintf(stderr,"ScreenSpace shader compilation failed: %s\n",Error.c_str());
            return false;
        }
        Readback=Ctx.RHI->CreateBuffer(Desc);
        return Readback.IsValid();
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Readback.IsValid()) Ctx.RHI->DestroyBuffer(Readback);
        Readback={};
    }
    void OnDeviceFault() noexcept override { Readback={}; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Input=Ctx.Blackboard->Find<FRenderViews>();
        if (!Input) return Ctx.RequestAbort();
        SC::FScreenView V{Input->Main.SceneDepth.Texture,Input->Main.SceneColor.Texture,Input->Main.GBuffer.NormalRoughness};
        V.SkySH[0]={.886227f,.886227f,.886227f};
        V.PreviousViewProjection[0]=1;
        V.PreviousViewProjection[5]=-1;
        V.PreviousViewProjection[11]=-1;
        V.PreviousViewProjection[14]=V.Near;
        SC::FProbeGather Options;
        Options.Downsample=13; // partial probes at the right and bottom
        SC::FScreenProbes First,Second;
        if (!Screen->RecordGather(Ctx,V,Options,First)) return Ctx.RequestAbort();
        Options.History=First.Images;
        if (!Screen->RecordGather(Ctx,V,Options,Second)) return Ctx.RequestAbort();
        SC::FHybridReflections Config;
        SC::FReflectionOutput Raw,Filtered;
        if (!Screen->RecordReflections(Ctx,V,Config,Raw)) return Ctx.RequestAbort();
        Config.Probes=&Second;
        Config.History=Raw.Radiance;
        if (!Screen->RecordReflections(Ctx,V,Config,Filtered)) return Ctx.RequestAbort();

        const auto Dest=Ctx.Builder.ImportExternalBuffer(Desc.DebugName,Readback,Desc,ERHIBufferState::TransferDst);
        const std::array Src{Second.Images.Radiance,Second.Images.Radiance,Filtered.Radiance,Filtered.Radiance};
        const auto Tiles=Filtered.Tiles;
        if (!Ctx.Builder.AddPass("Test.ScreenSpaceReadback",[=](IRDGPassBuilder& P) -> FRDGExecuteFn
        {
            if (!P.ReadTexture(Src[0],ERHITextureState::TransferSrc)
                || !P.ReadTexture(Src[2],ERHITextureState::TransferSrc)
                || !P.ReadBuffer(Tiles,ERHIBufferState::TransferSrc)
                || !P.WriteBuffer(Dest,ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                constexpr int Coords[4]{0,40,0,70};
                const auto D=C.GetRHIBuffer(Dest);
                for (unsigned I=0;I<4;++I)
                {
                    const FRHITextureCopyRegion Region{0,0,1,{Coords[I],Coords[I],0},{1,1,1}};
                    C.CommandList.CopyTextureToBuffer(C.GetRHITexture(Src[I]),D,Region,I*8);
                }
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Tiles),D,8,0,32);
            };
        },ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
};

void CheckCaptureSources(const SC::ISurfaceCache& Cache, const SC::FMesh& SourceMesh)
{
    // Two instances in one batch share mesh and material. The left instance
    // opts out of GI. The right opts out of regular captures only.
    FView GI;
    GI.Scene=BuildScene(EScene::All,false,{},true);
    GI.VisibilityMask=Instances;
    SC::FCapture Capture;
    std::string Error;
    FCardCaptureSource LeftSource,RightSource;
    for (std::uint32_t I=0;I<GI.Scene->Candidates.size();++I)
    {
        const auto& C=GI.Scene->Candidates[I];
        if (C.VisibilityMask!=Instances) continue;
        const auto X=GI.Scene->Objects[C.Draw.ObjectIndex].World[12];
        auto& Source=X<0 ? LeftSource : RightSource;
        Source={GI.Scene.get(),I,&SourceMesh};
    }
    EXPECT(LeftSource.Scene && RightSource.Scene);
    // Refer only to one chosen representation per instance. Excluded inputs
    // never consume card space and do not require geometry preparation.
    LeftSource.Mesh=nullptr;
    std::array<FCardCaptureSource,65> Sources;
    Sources.fill(LeftSource);
    Sources.back()=RightSource;
    const auto Bake=[&]{return BuildSurfaceCapture(GI,Sources,Cache,128,Capture,Error);};
    EXPECT(!Bake() && !Error.empty() && Capture.Objects.empty());
    GI.IndirectCapture=true;
    EXPECT(Bake() && Error.empty() && Capture.Objects.size()==1 && Capture.Objects[0].Meta[0]==SourceMesh.Id);
    EXPECT(Capture.Cards.size()==1 && Capture.Texels.size()==64*64*14 && Capture.PhysicalPages==1);
    const auto Original=GI.Scene;
    GI.Scene=BuildScene(EScene::All,false,{},true);
    EXPECT(!Bake() && !Error.empty() && Capture.Objects.empty() && Capture.Texels.empty());
    GI.Scene=Original;
    Sources.back().CandidateIndex=UINT32_MAX;
    EXPECT(!Bake() && !Error.empty());
    Sources.back()=RightSource;
    Sources.back().Mesh=nullptr;
    EXPECT(!Bake() && !Error.empty());
    Sources.back()=RightSource;
    EXPECT(Bake() && !Capture.Cards.empty());
    Sources.front()=RightSource; // Duplicate capture IDs among selected sources remain invalid.
    EXPECT(!Bake() && !Error.empty() && Capture.Cards.empty());
    Sources.front()=LeftSource;
    EXPECT(Bake() && Error.empty() && !Capture.Cards.empty());
    GI.VisibilityMask=Foliage;
    EXPECT(Bake() && Error.empty() && Capture.Cards.empty() && !Capture.Lookup.Nodes());
}

void CheckSurfaceCache(FRun& Run)
{
    FCardProducer P;
    EXPECT(P.Cache);
    const std::array Quad{FVec3{-.8f,-.8f,.5f},FVec3{.8f,-.8f,.5f},
                          FVec3{.8f,.8f,.5f},FVec3{-.8f,.8f,.5f}};
    const std::array Triangles{0u,1u,2u,0u,2u,3u};
    SC::FMesh M{42,Quad,{},Triangles,{.5f,.5f,.5f},{.25f,.25f,.25f},1,64};
    std::string Error;
    CheckCaptureSources(*P.Cache,M);
    EXPECT(P.Cache->Build({&M,1},128,P.Capture,Error));
    EXPECT(P.Capture.Cards.size()==1 && P.Capture.PhysicalPages==1 && P.Capture.Texels.size()==64*64*14);
    const auto& Card=P.Capture.Cards.front();
    const auto& Set=P.Capture.Objects.front();
    const FVec3 Delta{Card.WorldOrigin[0]-Set.WorldBoundsCenter[0],
                      Card.WorldOrigin[1]-Set.WorldBoundsCenter[1],
                      Card.WorldOrigin[2]-Set.WorldBoundsCenter[2]};
    const FVec3 Reach{Card.WorldAxisXExtentX[3],Card.WorldAxisYExtentY[3],3.f*Card.CenterExtentZ[3]};
    EXPECT(Set.WorldBoundsExtent[3]>Delta.Length()+Reach.Length());
    auto Invalid=M;
    const std::array Broken{0u,1u,4u};
    Invalid.Indices=Broken;
    EXPECT(!P.Cache->Build({&Invalid,1},128,P.Capture,Error) && !Error.empty() && P.Capture.Cards.size()==1);
    auto Double=M;
    Double.TwoSided=true;
    SC::FCapture Test;
    EXPECT(P.Cache->Build({&Double,1},128,Test,Error) && Test.Cards.size()==2 && Test.PhysicalPages==1);
    auto Clustered=M;
    Clustered.Clustered=true;
    EXPECT(P.Cache->Build({&Clustered,1},128,Test,Error) && !Test.Cards.empty());
    const auto PriorCards=Test.Cards.size();
    std::array<SC::FMesh,65> Full;
    for (unsigned I=0;I<Full.size();++I) { Full[I]=M; Full[I].Resolution=16; Full[I].Id=I; }
    EXPECT(!P.Cache->Build(Full,128,Test,Error) && Test.Cards.size()==PriorCards);
    EXPECT(P.Cache->Build({Full.data(),64},128,Test,Error) && Test.Cards.size()==64 && Test.PhysicalPages==1);
    EXPECT(Test.Lookup.Nodes()==15 && Test.Lookup.Matches(Test.Objects));
    EXPECT(!P.Capture.Lookup.Nodes());
    SC::FSkyDome Dome;
    Dome.HorizonColor=Dome.ZenithColor=Dome.GroundColor={.25f,.25f,.25f};
    Dome.SunDiskIntensity=0;
    EXPECT(!P.Cache->BakeSky(Dome,13,P.Sky));
    EXPECT(P.Cache->BakeSky(Dome,16,P.Sky));
    EXPECT(P.Sky.Cube.size()==(256+64+16+4+1)*24 && std::abs(P.Sky.SH[0][1]-.886227f)<.0001f);
    for (unsigned I=1;I<9;++I) EXPECT(std::abs(P.Sky.SH[I][1])<.0001f);

    P.Request.Capture=std::make_shared<const SC::FCapture>(P.Capture);
    P.Request.Sky=std::make_shared<const SC::FSky>(P.Sky);
    P.Request.SkyScale=0;
    auto& Renderer=Run.Assets.Renderer;
    EXPECT(Renderer.AttachExternalFeature(&P));
    struct FGuard
    {
        FRenderer& Owner;
        FCardProducer& Producer;
        FView& View;
        ~FGuard()
        {
            View={};
            if (!Owner.DetachExternalFeature(&Producer)) Owner.Shutdown();
        }
    } Guard{Renderer,P,Run.View};
    FSurfaceCache Cards{};
    Cards.Provider=&P.Output.Binding;
    FLighting Light;
    Light.SurfaceCache=&Cards;
    Light.SkyScale=0;
    Light.Camera={.18f,0,1.5f};
    Run.View={};
    Run.View.Scene=BuildScene(EScene::All);
    Run.View.Heights={&Run.Assets.HeightImage,1};
    Run.View.Lighting=&Light;
    const auto Measure=[&]
    {
        const auto G=Run.Enqueue(Static,1,0);
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
        Run.Read(G.Slot);
        constexpr unsigned X=static_cast<unsigned>(.59f*Side);
        return std::to_integer<int>(Run.Pixels[(Side/2*Side+X)*4+1]);
    };
    const int Cold=Measure();
    EXPECT(P.InvalidInputRejected && Cold>=63 && Cold<=65 && P.Output.RelitTiles==64
           && P.Output.TextureUploadBytes==P.Capture.Texels.size()+P.Sky.Cube.size()*2);
    const auto Bytes=P.Output.TextureUploadBytes;
    P.Request.SunRadiance={.5f,.5f,.5f};
    const int Sun=Measure();
    EXPECT(Sun>=126 && Sun<=130 && !P.Output.TextureUploadBytes && !P.Output.HistoryCopyBytes);
    P.Shadow=&Run.Assets.HeightImage; // the right half blocks sun at z=.5
    EXPECT(Measure()==Cold);
    EXPECT(Measure()==Cold && P.Output.RelitCards==1); // Unversioned depth may have changed.
    P.Request.SunDepthRevision=11;
    EXPECT(Measure()==Cold && P.Output.RelitCards==1);
    EXPECT(Measure()==Cold && !P.Output.RelitCards);
    // A stale graph handle must fail both the no-change and all-deferred
    // paths. Restoring the input must still relight the changed projection.
    P.Request.SunDepth=P.PreviousDepth;
    for (unsigned I=0; I<2; ++I)
    {
        if (I)
        {
            ++P.Request.SunDepthRevision;
            P.Request.CardBudget=0;
            P.Request.MaxDeferredUpdates=1;
        }
        const auto F=Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(F).Frame==F);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}));
    }
    P.Request.SunDepth={};
    P.Request.CardBudget=UINT32_MAX;
    P.Request.MaxDeferredUpdates=0;
    EXPECT(Measure()==Cold && P.Output.RelitCards==1);
    P.Shadow=nullptr;
    SC::FLight Local;
    Local.Position=Light.Camera;
    Local.Radius=3;
    Local.Radiance={1,1,1};
    P.Request.Lights={&Local,1};
    EXPECT(Measure()>Sun);
    P.Request.Lights={};
    EXPECT(Measure()==Sun);
    EXPECT(Measure()==Sun && !P.Output.RelitTiles && !P.Output.TextureUploadBytes);
    Cards.Scale=0;
    Light.SkyScale=1;
    Cards.SpecularScale=0;
    const int Sky=Measure();
    EXPECT(Sky>=63 && Sky<=65);
    Cards.SpecularScale=8;
    const int Reflected=Measure();
    EXPECT(Reflected>=Sky+18 && Reflected<=Sky+23);
    P.Request.SunRadiance={};
    P.Request.SkyScale=1;
    Cards.Scale=1;
    Light.SkyScale=0;
    const int Diffuse=Measure();
    EXPECT(Diffuse>=94 && Diffuse<=98);
    P.Request.SkyScale=0;
    P.Request.Bounce=.5f;
    P.Request.BounceDistance=.00001f;
    // Changing illumination discards the old history before any bounce.
    EXPECT(Measure()==Cold && P.Output.HistoryReset && !P.Output.HistoryCopyBytes);
    EXPECT(Measure()>Cold && P.Output.HistoryCopyBytes==128*128*8);
    P.Request.BounceDistance=.1f;
    EXPECT(Measure()==Cold);
    P.Request.Bounce=0;
    EXPECT(Measure()==Cold && P.Output.HistoryReset);
    // Warm, asynchronous graphs use the same persistent images. Do not wait
    // between submissions. Counts reflect declaration, not retirement.
    constexpr unsigned Samples=12;
    std::array<FRDGExecution,Samples> Runs;
    const auto Start=std::chrono::steady_clock::now();
    for (auto& G : Runs)
    {
        G=Run.Enqueue(Static,1,0);
        EXPECT(!P.Output.TextureUploadBytes && !P.Output.HistoryCopyBytes && !P.Output.RelitTiles
            && P.Output.Update==SC::EUpdate::ReadOnly);
    }
    EXPECT(Renderer.WaitForSubmissions());
    for (const auto& G : Runs) EXPECT(G.GetStatus()==ERDGSubmitStatus::Accepted);
    const auto Elapsed=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-Start).count();
    EXPECT(Measure()==Cold);
    P.Request.Capture=std::make_shared<const SC::FCapture>(Test);
    EXPECT(std::abs(Measure()-Cold)<=1 && P.Output.RelitCards==64);
    EXPECT(P.Output.Binding.IndexedObjects);
    // Same size and object IDs, different bound. The immutable capture must
    // reject the altered data before uploading a stale lookup packet.
    const auto GoodCapture=P.Request.Capture;
    Test.Objects[2].WorldBoundsCenter[0] += 1.f;
    P.Request.Capture=std::make_shared<const SC::FCapture>(Test);
    const auto Number = Run.Tasks.Frame()+1;
    EXPECT(Run.Tasks.Advance(Number).Frame==Number);
    EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}));
    Test.Objects[2].WorldBoundsCenter[0] -= 1.f;
    P.Request.Capture=GoodCapture;
    P.Request.CardBudget=1;
    P.Request.SunRadiance={.5f,.5f,.5f};
    constexpr std::array Hot{SC::FFeedback{57,16},SC::FFeedback{57,4},SC::FFeedback{3,19}};
    P.Request.Feedback=Hot;
    P.Request.FeedbackSource=P.Request.Capture;
    P.Request.MaxDeferredUpdates=2;
    EXPECT(Measure()>=Cold && P.Output.RelitCards==1 && P.Output.RelitTiles==4
        && P.Output.FirstUpdated==57 && P.Output.InvalidatedCards==64
        && P.Output.Binding.DeferredCards==63 && P.Output.Binding.OldestDeferred==1
        && !P.Output.TextureUploadBytes && !P.Output.HistoryCopyBytes);
    EXPECT(Measure()>=Cold && P.Output.FirstUpdated==3 && P.Output.RelitCards==1
        && P.Output.Binding.DeferredCards==62 && P.Output.Binding.OldestDeferred==2);
    // Even persistent hot feedback cannot delay those 62 cards further.
    EXPECT(std::abs(Measure()-Sun)<=1 && P.Output.RelitCards==62 && P.Output.OverBudgetCards==61
        && !P.Output.Binding.DeferredCards && !P.Output.Binding.OldestDeferred);
    EXPECT(std::abs(Measure()-Sun)<=1 && P.Output.Update==SC::EUpdate::ReadOnly);
    P.Request.SunRadiance={};
    P.Request.CardBudget=0;
    P.Request.Feedback={};
    P.Request.FeedbackSource.reset();
    EXPECT(std::abs(Measure()-Sun)<=1 && P.Output.Update==SC::EUpdate::Deferred
        && P.Output.Binding.DeferredCards==64 && !P.Output.RelitCards);
    P.Request.MaxDeferredUpdates=0;
    P.Request.Blend=0;
    EXPECT(std::abs(Measure()-Cold)<=1 && P.Output.HistoryReset && P.Output.OverBudgetCards==64);
    P.Request.Blend=1;
    P.Request.CardBudget=UINT32_MAX;
    {
        // A soft zero allowance still initializes every card. Hard byte
        // rejection and abort must not turn a failed update into a hit.
        FRenderAllocation Allocation;
        Allocation.Feature=&P;
        Allocation.WorkItems=0;
        FRenderFrameParams Params;
        Params.UserFrameData=&Run.View;
        Params.Budget.Allocations={&Allocation,1};
        const auto Submit=[&]
        {
            const auto Frame=Run.Tasks.Frame()+1;
            EXPECT(Run.Tasks.Advance(Frame).Frame==Frame);
            return Renderer.RenderFrame(Run.Tasks,Params);
        };
        P.Request.SunRadiance={.5f,.5f,.5f};
        Allocation.Bytes=1;
        EXPECT(!Submit() && Allocation.Usage.Rejected);
        Allocation.Bytes=UINT64_MAX;
        P.AbortAfterRecord=true;
        EXPECT(!Submit());
        // The rejected writer never touched the old atlas. Reverting to its
        // lighting is a read-only hit without host-side cancellation.
        P.AbortAfterRecord=false;
        P.Request.SunRadiance={};
        EXPECT(std::abs(Measure()-Cold)<=1 && P.Output.Update==SC::EUpdate::ReadOnly);
        P.Request.SunRadiance={.5f,.5f,.5f};
        P.Cache->Reset(); // A cold bake is mandatory even with zero work allowance.
        const auto G=Submit();
        EXPECT(G && Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
        EXPECT(Allocation.Usage.OverTarget && Allocation.Usage.Charged==64
            && Allocation.Usage.Bytes>P.Output.TextureUploadBytes
            && P.Output.OverBudgetCards==64 && P.Output.Update==SC::EUpdate::Upload);
        EXPECT(std::abs(Measure()-Sun)<=1 && P.Output.Update==SC::EUpdate::ReadOnly);
        P.Request.SunRadiance={};
    }
    {
        // Exercise the indexed path. Only previous and current receivers of
        // a moving light need updating. Removing it must clear the old one.
        std::array<std::array<FVec3,4>,9> Points;
        std::array<SC::FMesh,9> Spread;
        for (unsigned I=0;I<Spread.size();++I)
        {
            Points[I]=Quad;
            for (auto& V : Points[I]) V.X+=float(I)*8.f;
            Spread[I]=Full[I];
            Spread[I].Positions=Points[I];
        }
        SC::FCapture Separated;
        EXPECT(P.Cache->Build(Spread,128,Separated,Error) && Separated.Lookup.Nodes());
        P.Request.Capture=std::make_shared<const SC::FCapture>(std::move(Separated));
        EXPECT(std::abs(Measure()-Cold)<=1 && P.Output.RelitCards==9);
        P.Request.Lights={&Local,1};
        EXPECT(Measure()>Cold+1 && P.Output.RelitCards==1);
        Local.Position[0]+=8.f;
        EXPECT(std::abs(Measure()-Cold)<=1 && P.Output.RelitCards==2);
        P.Request.Lights={};
        EXPECT(std::abs(Measure()-Cold)<=1 && P.Output.RelitCards==1);
        // A delayed hot ID from the old bake cannot index the new atlas.
        P.Request.Feedback=Hot;
        P.Request.FeedbackSource=GoodCapture;
        EXPECT(std::abs(Measure()-Cold)<=1 && P.Output.Update==SC::EUpdate::ReadOnly);
        P.Request.Feedback={};
        P.Request.FeedbackSource.reset();
        P.Request.Sky=std::make_shared<const SC::FSky>(P.Sky);
        EXPECT(std::abs(Measure()-Cold)<=1 && P.Output.Update==SC::EUpdate::Upload);
        // Optional bounce must neither allocate a history copy on a zero
        // allowance nor starve a card under persistent feedback pressure.
        P.Request.Bounce=.25f;
        P.Request.CardBudget=0;
        EXPECT(std::abs(Measure()-Cold)<=1 && P.Output.HistoryReset && P.Output.OverBudgetCards==9);
        EXPECT(std::abs(Measure()-Cold)<=1 && !P.Output.RelitCards && !P.Output.HistoryCopyBytes);
        constexpr std::array AlwaysHot{SC::FFeedback{3,1024}};
        P.Request.Feedback=AlwaysHot;
        P.Request.FeedbackSource=P.Request.Capture;
        P.Request.CardBudget=1;
        for (unsigned I=0;I<Spread.size();++I)
        {
            Measure();
            EXPECT(P.Output.FirstUpdated==I && P.Output.RelitCards==1 && !P.Output.InvalidatedCards
                && P.Output.HistoryCopyBytes==128*128*8);
        }
        P.Request.Bounce=0;
        P.Request.CardBudget=UINT32_MAX;
        P.Request.Feedback={};
        P.Request.FeedbackSource.reset();
    }
    {
        const auto Original=Run.View.Scene;
        auto Changed=std::make_shared<FScene>(*Original);
        auto Extra=M;
        Extra.Id=91;
        Extra.Emissive={1,1,1};
        FCardCaptureSource Receiver,Contributor;
        for (std::uint32_t I=0;I<Changed->Candidates.size();++I)
        {
            auto& C=Changed->Candidates[I];
            if (C.VisibilityMask==Static)
            {
                C.Intent.Set(ERenderParticipation::ContributeGI,false);
                Receiver={Changed.get(),I,&Extra};
            }
            if (C.VisibilityMask==Dynamic) Contributor={Changed.get(),I,&M};
        }
        EXPECT(Receiver.Scene && Contributor.Scene);
        Run.View.Scene=Changed;
        FView GI;
        GI.Scene=Changed;
        GI.IndirectCapture=true;
        GI.VisibilityMask=Static|Dynamic;
        const std::array Sources{Receiver,Contributor};
        SC::FCapture Current;
        const auto Bake=[&]{return BuildSurfaceCapture(GI,Sources,*P.Cache,128,Current,Error);};
        EXPECT(Bake() && Current.Objects.size()==1 && Current.Objects[0].Meta[0]==M.Id);
        P.Request.Capture=std::make_shared<const SC::FCapture>(Current);
        // The main view draws only the unselected object. It still receives
        // indirect light, without a contribution from its own bright card.
        EXPECT(Measure()==Cold && P.Output.RelitCards==1 && P.Output.TextureUploadBytes==Bytes);
        GI.VisibilityMask=Static;
        EXPECT(Bake() && Current.Objects.empty() && Current.Cards.empty());
        P.Request.Capture=std::make_shared<const SC::FCapture>(Current);
        const auto Frame=Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(Frame).Frame==Frame);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}));
        // No card atlas for an empty set. Keep the independent sky SH.
        P.Request.Capture=nullptr;
        Light.SurfaceCache=nullptr;
        Light.SkySH=P.Sky.SH;
        Light.SkyScale=1;
        EXPECT(Measure()==Sky && !P.Output.Binding.CardCount && !P.Output.TextureUploadBytes);
        GI.VisibilityMask=Static|Dynamic;
        EXPECT(Bake() && Current.Cards.size()==1);
        P.Request.Capture=std::make_shared<const SC::FCapture>(Current);
        Light.SurfaceCache=&Cards;
        Light.SkySH={};
        Light.SkyScale=0;
        EXPECT(Measure()==Cold && P.Output.TextureUploadBytes==Bytes);
        P.Request.Capture=std::make_shared<const SC::FCapture>(P.Capture);
        Run.View.Scene=Original;
    }
    P.Transient=true;
    EXPECT(Measure()==Cold && P.Output.TextureUploadBytes==Bytes);
    {
        FScreenCheck Post;
        EXPECT(Renderer.AttachExternalFeature(&Post));
        struct FPostGuard
        {
            FRenderer& Owner;
            FScreenCheck& Feature;
            ~FPostGuard() { if (!Owner.DetachExternalFeature(&Feature)) Owner.Shutdown(); }
        } Release{Renderer,Post};
        EXPECT(Measure()==Cold);
        std::array<std::uint16_t,20> Values{};
        EXPECT(Run.Assets.Device.ReadbackBuffer(Post.Readback,std::as_writable_bytes(std::span(Values))));
        std::printf("GPUDriven SPG sky=%04x history=%04x reflection=%04x history=%04x tiles=%u,%u\n",
            Values[0],Values[7],Values[8],Values[15],unsigned(Values[16]),unsigned(Values[18]));
        EXPECT(Values[0]>=0x33fe && Values[0]<=0x3402 && Values[3]==0x3c00);
        EXPECT(Values[8]>=0x33fe && Values[8]<=0x3402 && Values[11]==0x3c00);
        EXPECT(Values[7]==0x4000 && Values[15]==0x4000);
        EXPECT(Values[16]<=2 && !Values[17] && Values[18]<=2 && !Values[19]);
    }
    EXPECT(Run.Assets.Device.GetCounters().ValidationErrors==0);
    std::printf("GPUDriven SurfaceCache cards=%zu tiles=%u upload=%llu warm_texture_upload=0 warm_history_copy=0 cold=%d sun=%d SH=%d cube=%d graph_avg_us=%.2f\n",
        P.Capture.Cards.size(),P.Output.RelitTiles,static_cast<unsigned long long>(Bytes),Cold,Sun,Sky,Reflected,Elapsed/Samples);
}
