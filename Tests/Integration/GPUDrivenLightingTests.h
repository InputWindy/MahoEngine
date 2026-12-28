// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// Included by GPUDrivenTests.cpp inside its anonymous namespace. Only this
// downstream test pass performs GPU readback. The production passes do not.
struct FLightingProbe final : IRenderFeature
{
    using FStats = std::array<std::uint32_t,9>;
    FRHIBufferDesc Desc{sizeof(FStats), ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "Test.LightCounters"};
    FRHIBufferHandle Readback{};
    FLightingImage Pool{}, Cascade{};
    bool HasCounters = false;
    std::uint64_t ReservoirBytes = 0;

    std::string_view GetName() const noexcept override { return "GPUDriven.TestLighting"; }
    std::int32_t GetOrder() const noexcept override { return 602; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        // Fine blocker, coarse blocker, unused page, clear sky. The fine
        // blocker and sky are deliberately not physical neighbours in X.
        std::vector<std::uint32_t> Depth(256*256);
        for (unsigned Y=0; Y<128; ++Y)
        {
            std::fill_n(Depth.data()+Y*256,128,0x3f400000u);     // 0.75
            std::fill_n(Depth.data()+Y*256+128,128,0x3ec00000u); // 0.375
        }
        std::array<float,16*16> Atlas{};
        // Top left is blocked, top right lit, bottom left straddles a
        // vertical blocker, bottom right blocked. No adjacent tile bleed.
        for (unsigned Y=0; Y<16; ++Y)
        for (unsigned X=0; X<16; ++X)
            Atlas[Y*16+X]=(Y<8 ? X>=8 : X>=4 && X<8) ? .75f : .25f;
        Cascade.Desc={16,16,1,ERHIFormat::R32_SFloat,ERHITextureUsage::TransferDst|ERHITextureUsage::Sampled,"Test.Cascade"};
        Pool.Desc = {256,256,1,ERHIFormat::R32_UInt, ERHITextureUsage::TransferDst | ERHITextureUsage::Sampled, "Test.PhysicalShadow"};
        try
        {
            Readback = Ctx.RHI->CreateBuffer(Desc);
            Pool.Texture = Ctx.RHI->CreateTexture(Pool.Desc);
            Cascade.Texture=Ctx.RHI->CreateTexture(Cascade.Desc);
            if (Readback.IsValid() && Pool.Texture.IsValid() && Cascade.Texture.IsValid()
                && Ctx.RHI->UploadTextureBlocking(Cascade.Texture,std::as_bytes(std::span(Atlas)))
                && Ctx.RHI->UploadTextureBlocking(Pool.Texture, std::as_bytes(std::span(Depth)))) return true;
        }
        catch (...) { OnDetach(Ctx); throw; }
        OnDetach(Ctx);
        return false;
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Readback.IsValid()) Ctx.RHI->DestroyBuffer(Readback);
        if (Cascade.Texture.IsValid()) Ctx.RHI->DestroyTexture(Cascade.Texture);
        if (Pool.Texture.IsValid()) Ctx.RHI->DestroyTexture(Pool.Texture);
        OnDeviceFault();
    }
    void OnDeviceFault() noexcept override { Readback = {}; Pool = {}; Cascade = {}; }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Out = Ctx.Blackboard->Find<FOutput>();
        const auto* Images = Ctx.Blackboard->Find<FRenderViews>();
        if (!Images || !Out || !Images->Main.SceneColor.Texture.IsValid()
            || !Images->Main.GBuffer.BaseColorMetallic.IsValid()
            || Images->Main.GBuffer.BaseColorMetallic == Images->Main.SceneColor.Texture) return Ctx.RequestAbort();
        const auto Src = Out->Lighting.Counters;
        const auto Reservoir=Out->Lighting.Reservoirs;
        ReservoirBytes=Reservoir.IsValid() ? Ctx.Builder.GetBufferSize(Reservoir) : 0;
        HasCounters = Src.IsValid();
        if (!HasCounters) return;
        const auto Dst = Ctx.Builder.ImportExternalBuffer(Desc.DebugName, Readback, Desc, ERHIBufferState::TransferDst);
        if (!Ctx.Builder.AddPass("Test.CopyLightCounters", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Src, ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Dst, ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Src), C.GetRHIBuffer(Dst), sizeof(FStats));
            };
        }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
};

// The green quad is a horizontal receiver at Z = 0.5 m. A half plane
// above it ends exactly between two screen pixels and on a virtual page
// boundary. Normalise each pixel by its own unshadowed BRDF.
void CheckSunPenumbra(const FRun& Run, FLighting& Light, const FLightingImage& Pool, const auto& Measure)
{
    Run.ShadowInput.Prebuilt=nullptr;
    Measure();
    const auto Unshadowed=Run.Pixels;
    constexpr unsigned Edge=Side/2+12, Rows=24;
    constexpr float EdgeWorld=2.f*Edge/Side-1.f;
    constexpr unsigned Stride=VirtualShadow::TableStride;
    constexpr unsigned Valid=0xc8000000u;
    std::array<FShadowProjection,2> P{};
    std::vector<std::uint32_t> Table(2*Stride);
    FVirtualShadows Shadow{P,Table,{},Pool,2};
    Shadow.NearRadius=8;
    Shadow.Filter.RayNear=1.8f;
    Shadow.Filter.Steps=16;
    Run.ShadowInput.Prebuilt=&Shadow;
    // The coarse projection shifts the virtual edge and halves the depth
    // scale. A raw coarse depth of .375 would leak light if compared to the
    // fine receiver depth of .5625 at 1.5 m. Only the blocked side has
    // coarse coverage. The clear side always needs its own fine page.
    for (unsigned I=0; I<2; ++I)
    {
        const unsigned Boundary=I ? 40u : 64u;
        auto& M=P[I].WorldToShadowUv;
        M=FVertexObjectData::Identity;
        M[0]=M[5]=I ? 1.f/64 : 1.f/32;
        M[10]=I ? 1.f/16 : 1.f/8;
        M[12]=float(Boundary)/128-EdgeWorld*M[0];
        M[13]=.5f;
        auto& V=P[I].ShadowViewToClip;
        V=FVertexObjectData::Identity;
        V[0]=V[5]=2*M[0];
        V[10]=M[10];
        V[14]=.5f;
        P[I].Meta={I*Stride,0,16384,2};
        P[I].LightParams={EdgeWorld,0,1.5f,8};
        P[I].Params[2]=float(I);
        for (unsigned Y=62; Y<66; ++Y)
        for (unsigned X=Boundary-2; X<Boundary+2; ++X)
        {
            if (X<Boundary) Table[I*Stride+Y*128+X]=Valid | I;
            else if (!I) Table[I*Stride+Y*128+X]=Valid | 1025u; // physical (1,1)
        }
    }

    const auto Transition=[&](float Gap,float Angle,unsigned Rays)
    {
        Shadow.Filter.SourceAngle=Angle;
        Shadow.Filter.Rays=Rays;
        P[0].WorldToShadowUv[14]=.75f-(Gap+.5f)*P[0].WorldToShadowUv[10];
        P[1].WorldToShadowUv[14]=.375f-(Gap+.5f)*P[1].WorldToShadowUv[10];
        Measure();
        // Sum fractional coverage in pixel units, averaging over rows.
        // This checks both sides of the edge without assuming a ray sequence.
        float DarkSide=0,LitSide=0;
        for (unsigned Y=Side/2-Rows/2; Y<Side/2+Rows/2; ++Y)
        for (unsigned X=Edge-10; X<Edge+10; ++X)
        {
            const unsigned Index=(Y*Side+X)*4+1;
            const int Full=std::to_integer<int>(Unshadowed[Index]);
            const int GreenValue=std::to_integer<int>(Run.Pixels[Index]);
            EXPECT(Full>10 && Full<254 && GreenValue<=Full);
            if (!Rays || Angle==0 || X==Edge-10 || X==Edge+9)
                EXPECT(GreenValue==(X<Edge ? 0 : Full));
            const float Fraction=float(std::min(GreenValue,Full-GreenValue))/float(Full);
            (X<Edge ? DarkSide : LitSide)+=Fraction/Rows;
        }
        if (Rays && Angle==10 && Gap==1.5f) EXPECT(DarkSide>.5f && LitSide>.5f);
        return DarkSide+LitSide;
    };
    EXPECT(Transition(1.5f,10,0)==0);
    EXPECT(Transition(1.5f,0,16)==0);
    // For a disk source the integral of fractional coverage is roughly
    // 4/(3*pi) times the penumbra radius in pixels, here 1.19 and 3.56.
    const float Contact=Transition(.03125f,10,16);
    const float Close=Transition(.5f,10,16);
    const float Far=Transition(1.5f,10,16);
    const float Narrow=Transition(1.5f,3.333f,16);
    std::printf("GPUDriven SMRT fractional px contact=%.3f close=%.3f far=%.3f narrow=%.3f\n",
                Contact,Close,Far,Narrow);
    EXPECT(Contact<.4f && Close>.45f && Close<2.f);
    EXPECT(Far>2.f && Far<5.f && Far>Close*1.7f);
    EXPECT(Narrow>.45f && std::abs(Narrow-Close)<.7f);

    // Remove only the blocked fine pages. Rays traverse two clipmaps and
    // must test the same physical plane with a different UV and reverse Z.
    for (unsigned Y=62; Y<66; ++Y)
        Table[Y*128+62]=Table[Y*128+63]=0;
    EXPECT(Transition(1.5f,10,0)==0);
    const float Mixed=Transition(1.5f,10,16);
    EXPECT(std::abs(Mixed-Far)<.75f);
    Run.ShadowInput.Prebuilt=nullptr;

    // A different receiver requesting L0 can put a valid page into L1
    // under pressure. Our pixel requests L1 and must skip that page for L2.
    // At z = 4.2 the blocker is outside L1 (ends at 3.5) but maps to .75
    // in L2. Both transforms use the live producer's page and depth snaps.
    const auto SavedCamera=Light.Camera;
    Light.Camera={.18f,0,.8f};
    const int Lit=Measure();
    EXPECT(Lit>10);
    constexpr float Radius=.175f;
    std::array<FShadowProjection,3> Levels{};
    std::vector<std::uint32_t> Pages(3*Stride);
    for (unsigned I=0; I<3; ++I)
    {
        auto& Level=Levels[I];
        const float Width=4*Radius*float(1u<<I);
        auto& M=Level.WorldToShadowUv;
        M[1]=M[4]=1/Width; // light travels along -Z, axes are +Y and +X
        M[10]=.25f/Width;
        M[12]=.5f;
        M[13]=.5f-std::round(Light.Camera[0]*128/Width)/128;
        M[14]=std::round((.5f-Light.Camera[2]*M[10])*8)/8;
        M[15]=1;
        auto& V=Level.ShadowViewToClip;
        V[0]=V[5]=2/Width;
        V[10]=-M[10];
        V[14]=.5f;
        V[15]=1;
        Level.Meta={I*Stride,0,16384,2u|16u};
        Level.Params={1,0,float(I),0};
        Level.LightParams={Light.Camera[0],0,Light.Camera[2],Radius};
    }
    // The selected pixel at (0.1796875, 0.0078125, 0.5) lies in
    // virtual page (64,64) on both L1 and L2 with room for the solar cone.
    constexpr unsigned Address=64*128+64;
    Pages[Stride+Address]=Valid|1025u;
    Pages[2*Stride+Address]=Valid;
    FVirtualShadows Pressured{Levels,Pages,{},Pool,3,Radius};
    Run.ShadowInput.Prebuilt=&Pressured;
    for (unsigned Rays : {0u,4u})
    {
        Pressured.Filter.Rays=Rays;
        Pages[Stride-1]=0;
        EXPECT(Measure()==Lit);
        Pages[Stride-1]=1;
        EXPECT(Measure()==0);
    }
    Run.ShadowInput.Prebuilt=nullptr;
    Light.Camera=SavedCamera;
}

// Check the actual graph buffer size and isolate the sampling and reuse
// timestamps. Counters are copied by the test pass only. Never wait per graph.
unsigned MeasureMegaLights(FRun& Run, const FLightingProbe& Probe, const FMegaLights& Settings, FRHIExtent2D Extent)
{
    auto& Renderer=Run.Assets.Renderer;
    const auto Before=Run.Assets.Device.GetCounters();
    constexpr unsigned Warmup=8, Samples=24;
    std::array<FRDGExecution,Warmup+Samples> Graphs;
    unsigned Timed=0;
    std::uint64_t Last=0;
    double SampleMs=0, ReuseMs=0;
    for (unsigned I=0; I<Graphs.size(); ++I)
    {
        Graphs[I]=Run.Enqueue(Static,1,0);
        EXPECT(Probe.ReservoirBytes==8ull*Extent.Width*Extent.Height);
        if (I<Warmup) continue;
        const auto& Timings=Renderer.GetLastGpuTimings();
        if (Timings.empty()) continue;
        const auto Id=Timings.front().GraphId;
        if (Id<Graphs[Warmup].GraphId || Id<=Last) continue;
        double Sample=-1, Reuse=-1;
        for (const auto& T : Timings)
        {
            if (T.GraphId!=Id) continue;
            if (T.PassName=="GPUDriven.MegaLightsSampling") Sample=T.DurationMs;
            if (T.PassName=="GPUDriven.MegaLightsReuse") Reuse=T.DurationMs;
        }
        if (Sample<0 || (Settings.SpatialSamples>1 && Reuse<0)) continue;
        if (Settings.SpatialSamples==1) EXPECT(Reuse<0);
        Last=Id;
        SampleMs+=Sample;
        if (Reuse>=0) ReuseMs+=Reuse;
        ++Timed;
    }
    EXPECT(Renderer.WaitForSubmissions());
    for (const auto& G:Graphs) EXPECT(G.GetStatus()==ERDGSubmitStatus::Accepted);
    const auto After=Run.Assets.Device.GetCounters();
    EXPECT(After.Readbacks==Before.Readbacks && After.BlockingUploads==Before.BlockingUploads);
    const auto Passes=Renderer.GetLastCompileStats().ExecutedPassCount;
    std::printf("MegaLights extent=%ux%u taps=%u bytes=%llu passes=%u samples=%u ",Extent.Width,Extent.Height,
        Settings.SpatialSamples,static_cast<unsigned long long>(Settings.ReservoirBytesFor(Extent)),Passes,Timed);
    if (Timed) std::printf("gpu_sample_avg_us=%.2f gpu_reuse_avg_us=%.2f\n",SampleMs*1000/Timed,ReuseMs*1000/Timed);
    else std::printf("gpu_sample_avg_us=n/a gpu_reuse_avg_us=n/a\n");
    return Passes;
}

void CheckLighting(FRun& Run)
{
    auto& Renderer = Run.Assets.Renderer;
    auto& Device = Run.Assets.Device;
    FLightingProbe Probe;
    EXPECT(Renderer.AttachExternalFeature(&Probe));
    struct FGuard
    {
        FRenderer& Owner;
        FLightingProbe& Pass;
        FRun& Host;
        ~FGuard()
        {
            Host.View = {};
            Host.ShadowInput.Reset();
            if (!Owner.DetachExternalFeature(&Pass)) Owner.Shutdown();
        }
    } Guard{Renderer, Probe, Run};
    FLighting Light;
    Run.View = {};
    Run.View.Scene = BuildScene(EScene::All);
    Run.View.Heights = {&Run.Assets.HeightImage,1};
    Run.View.Lighting = &Light;
    Light.Camera = {.18f,0,1.5f};
    FLightingProbe::FStats Counts{};
    const auto Measure = [&]
    {
        const auto Graph = Run.Enqueue(Static,1,0);
        EXPECT(Renderer.WaitForSubmissions() && Graph.GetStatus() == ERDGSubmitStatus::Accepted);
        Run.Read(Graph.Slot);
        Run.Pixel(.9f,Clear);
        Counts.fill(0);
        if (Probe.HasCounters)
            EXPECT(Device.ReadbackBuffer(Probe.Readback, std::as_writable_bytes(std::span(Counts))));
        constexpr auto X = static_cast<unsigned>(.59f * Side);
        return std::to_integer<int>(Run.Pixels[(Side/2 * Side + X)*4+1]);
    };
    const auto RejectLighting = [&]
    {
        const auto Frame = Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(Frame).Frame==Frame);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}));
    };
    EXPECT(Measure() == 0);
    Light.Background = FHemisphereBackground{{1,-1,0},{1,0,1}};
    RejectLighting();
    Light.Background = FHemisphereBackground{{1,0,0},{1,0,1}};
    {
        const auto Graph = Run.Enqueue(Static,1,0);
        EXPECT(Renderer.WaitForSubmissions() && Graph.GetStatus()==ERDGSubmitStatus::Accepted);
        Run.Read(Graph.Slot);
        // The orthographic view has only horizontal rays. Every background
        // pixel sees the midpoint, and occupied pixels remain unaffected.
        const auto Sky = (Side/2*Side + Side*9/10)*4;
        EXPECT(Run.Pixels[Sky]==std::byte{255} && Run.Pixels[Sky+1]==std::byte{0});
        EXPECT(std::abs(std::to_integer<int>(Run.Pixels[Sky+2])-128)<=1);
        EXPECT(Run.Pixels[(Side/2*Side+unsigned(.59f*Side))*4]==std::byte{0});
    }
    // At this translation the two unprojected float positions would
    // coincide. The orthographic ray must still see the same horizon.
    Run.View.ViewProjection[14] = -1.e8f;
    {
        const auto Graph = Run.Enqueue(Static,1,0);
        EXPECT(Renderer.WaitForSubmissions() && Graph.GetStatus()==ERDGSubmitStatus::Accepted);
        Run.Read(Graph.Slot);
        const auto Sky = (Side/2*Side + Side*9/10)*4;
        EXPECT(Run.Pixels[Sky]==std::byte{255} && Run.Pixels[Sky+1]==std::byte{0});
        EXPECT(std::abs(std::to_integer<int>(Run.Pixels[Sky+2])-128)<=1);
    }
    Run.View.ViewProjection[14] = 0;
    Light.Background.reset();
    EXPECT(Measure() == 0);
    // The green pixel is exactly one metre along -Z from this eye. At the
    // density base, ln(2) halves radiance on a horizontal one-metre ray.
    constexpr auto FogX=static_cast<unsigned>(.59f*Side);
    constexpr float FogY=1.f/Side;
    Light.Camera={(2.f*FogX+1.f)/Side-1.f,FogY,1.5f};
    Light.FogColor={.25f,.5f,.75f};
    Light.FogBaseHeight=FogY;
    Light.FogDensity=-1;
    RejectLighting();
    Light.FogDensity=.69314718f;
    Light.FogColor[0]=std::numeric_limits<float>::quiet_NaN();
    RejectLighting();
    Light.FogColor[0]=.25f;
    Light.FogStartDistance=-1;
    RejectLighting();
    Light.FogStartDistance=20;
    Light.FogHeightFalloff=-1;
    RejectLighting();
    Light.FogHeightFalloff=1;
    Light.FogBaseHeight=std::numeric_limits<float>::infinity();
    RejectLighting();
    Light.FogBaseHeight=FogY;
    EXPECT(Measure()==0); // inside start distance
    Light.FogStartDistance=.5f;
    EXPECT(std::abs(Measure()-37)<=1);
    Light.FogStartDistance=0;
    const auto Fog=Measure();
    EXPECT(std::abs(Fog-64)<=1);
    Light.Camera[1]=FogY+1;
    EXPECT(std::abs(Measure()-59)<=1); // analytic falling density
    Light.Camera[1]=FogY+1000;
    EXPECT(std::abs(Measure()-64)<=1); // no 0 * infinity on a long descent
    Light.Camera[1]=FogY;
    Light.FogBaseHeight=FogY-1;
    EXPECT(std::abs(Measure()-29)<=1);
    Light.FogBaseHeight=FogY;
    Run.View.Sun={0,0,1,1};
    Light.SunRadiance.fill(.5f);
    Light.FogDensity=0;
    const int NoFog=Measure();
    Light.FogDensity=.69314718f;
    const int SunFog=Measure();
    // Unit phase, hence 1 + 1.5 * 0.5 times the ambient inscattering.
    EXPECT(std::abs(2*SunFog-NoFog-223)<=3);
    Run.View.Sun[3]=0;
    Light=FLighting{};
    Light.Camera={.18f,0,1.5f};
    Light.SkySH[0] = {1,1,1};
    const int Sky = Measure();
    EXPECT(Sky>=71 && Sky<=73);
    Light.AmbientLift=1;
    EXPECT(std::abs(Measure()-2*Sky)<=1);
    for (const float Invalid : {-1.f,1.01f,std::numeric_limits<float>::quiet_NaN()})
    {
        Light.AmbientLift=Invalid;
        RejectLighting();
    }
    Light.AmbientLift=0;
    Light.SkySH[0] = {};
    std::vector<FLocalLight> Lights(1);
    Lights.front().Position = {.18f,0,1.5f};
    Lights.front().Radius = 3;
    Lights.front().Radiance = {.5f,.5f,.5f};
    Light.Lights = Lights;
    const int Single = Measure();
    EXPECT(Single>4 && Single<254 && Counts[0] == 1 && Counts[1] && Counts[2] && Counts[4] == 1);
    Lights.front().Type = ELocalLight::Spot;
    Lights.front().Direction[2] = 1;
    EXPECT(Measure() == 0);
    Lights.front().Direction[2] = -1;
    EXPECT(std::abs(Measure()-Single)<=1);
    Lights.front().Type = ELocalLight::Point;
    Lights.resize(1024,Lights.front());
    for (auto& Item : Lights) Item.Radiance.fill(.5f/1024);
    Light.Lights = Lights;
    EXPECT(std::abs(Measure()-Single)<=2);
    EXPECT(Counts[0]==1024 && Counts[3]>0 && Counts[4]==1024);
    const auto Overlap = Counts[4];

    Light.Path = ELightPath::MegaLights;
    Lights.resize(4096,Lights.front());
    for (auto& Item : Lights) Item.Radiance.fill(.5f/4096);
    Light.Lights = Lights;
    Light.Mega = {8,5,1,17713};
    EXPECT(std::abs(Measure()-Single)<=2);
    EXPECT(Counts[0]==4096 && Counts[5] && Counts[6]==Counts[5]*Light.Mega.Candidates
        && Counts[7] && Counts[8]);
    const auto Candidates = Counts[6];
    const auto Merges = Counts[8];
    static_assert(FMegaLights{}.ReservoirBytesFor({3840,2160}) == 132710400);
    static_assert(FMegaLights{}.ReservoirBytesFor({UINT32_MAX,UINT32_MAX}) == 0);
    static_assert(FMegaLights{65}.ReservoirBytesFor({1,1}) == 0);
    static_assert(FMegaLights{1,1,0}.ReservoirBytesFor({1,1}) == 0);
    const auto FullBytes = Light.Mega.ReservoirBytesFor({Side,Side});
    EXPECT(FullBytes == 16u*Side*Side);
    Light.Mega.MaxReservoirBytes = FullBytes-1;
    RejectLighting();
    Light.Mega.MaxReservoirBytes = FullBytes;
    EXPECT(std::abs(Measure()-Single)<=2 && Counts[7] && Counts[8]);
    const auto WithReuse=MeasureMegaLights(Run,Probe,Light.Mega,{Side,Side});
    Light.Mega.SpatialSamples = 1;
    EXPECT(Light.Mega.ReservoirBytesFor({Side,Side}) == FullBytes/2);
    Light.Mega.MaxReservoirBytes = FullBytes/2-1;
    RejectLighting();
    Light.Mega.MaxReservoirBytes = FullBytes/2;
    EXPECT(std::abs(Measure()-Single)<=2 && Counts[5] && Counts[6] == Candidates && Counts[7] && !Counts[8]);
    EXPECT(MeasureMegaLights(Run,Probe,Light.Mega,{Side,Side})+1==WithReuse);
    Light.Mega = {64,16,1,17713,FullBytes};
    EXPECT(std::abs(Measure()-Single)<=2 && Counts[5] && Counts[6] == Counts[5]*64 && Counts[8]);
    Light.Mega.SpatialSamples = 17;
    RejectLighting();
    Light.Mega = {};
    Light.Lights = {};
    Light.Path = ELightPath::Clustered;

    FSurfaceCard Card;
    Card.WorldOrigin[2] = .5f;
    Card.AtlasRect = {0,0,2,2};
    FSurfaceCardSet Set;
    Set.WorldBoundsCenter[2] = .5f;
    Set.WorldBoundsExtent = {1,1,1,0};
    Set.Meta[1] = 1;
    Set.Lookup[4] = 1u<<16;
    FSurfaceCache Cache{{&Card,1}, {&Set,1},
        {Run.Assets.Albedo.Texture,Run.Assets.Albedo.Desc},
        {Run.Assets.HeightImage.Texture,Run.Assets.HeightImage.Desc}, .4f, .5f};
    Light.SurfaceCache = &Cache;
    const int Indirect = Measure();
    EXPECT(Indirect==127 || Indirect==128);
    Cache.DepthTolerance = .01f;
    EXPECT(Measure()==0);
    {
        // The same raw tables, texture handles and pixels with and without
        // the lookup. Scatter the input order and leave a partial final leaf.
        using Clock = std::chrono::steady_clock;
        constexpr unsigned N = 4099;
        std::vector<FSurfaceCard> Input(N,Card);
        std::vector<FSurfaceCardSet> Objects(N,Set);
        for (unsigned I=0; I<N; ++I)
        {
            const float X = float(int((I*251u)%N) - int(N/2))*8.f;
            Input[I].WorldOrigin[0] = Objects[I].WorldBoundsCenter[0] = X;
            Objects[I].WorldBoundsExtent[3] = 3;
            Objects[I].Meta[2] = I;
        }
        SurfaceCache::FCardLookup Lookup;
        Cache.DepthTolerance = .4f;
        Cache.Cards = Input;
        Cache.Objects = Objects;
        const auto BuildStart = Clock::now();
        EXPECT(Lookup.Build(Objects));
        const auto BuildUs = std::chrono::duration<double,std::micro>(Clock::now()-BuildStart).count();
        EXPECT(Lookup.Matches(Objects) && Lookup.Nodes() == 1025);
        EXPECT(Lookup.Packet().size_bytes() == SurfaceCache::FCardLookup::TableBytes(N,true));
        const auto Time = [&](const SurfaceCache::FCardLookup* Index)
        {
            Cache.Lookup = Index;
            const auto Before = Device.GetCounters();
            constexpr unsigned Warmup = 8, Samples = 16;
            std::array<FRDGExecution,Warmup+Samples> Runs;
            std::uint64_t Previous = 0;
            unsigned Timed = 0;
            double Sum = 0;
            for (unsigned I=0; I<Runs.size(); ++I)
            {
                Runs[I] = Run.Enqueue(Static,1,0);
                if (I < Warmup) continue;
                for (const auto& Stamp : Renderer.GetLastGpuTimings())
                {
                    if (Stamp.PassName != "GPUDriven.Lighting" || Stamp.GraphId < Runs[Warmup].GraphId
                        || Stamp.GraphId <= Previous) continue;
                    Previous = Stamp.GraphId;
                    Sum += Stamp.DurationMs;
                    ++Timed;
                }
            }
            EXPECT(Renderer.WaitForSubmissions());
            for (const auto& Graph : Runs) EXPECT(Graph.GetStatus() == ERDGSubmitStatus::Accepted);
            const auto After = Device.GetCounters();
            EXPECT(After.Readbacks == Before.Readbacks && After.BlockingUploads == Before.BlockingUploads);
            std::printf("SurfaceCache mode=%s objects=%u lookup_build_us=%.2f nodes=%u input_bytes=%llu "
                "lighting_samples=%u lighting_avg_us=%.2f\n", Index ? "indexed" : "linear",N,
                Index ? BuildUs : 0.,Index ? Index->Nodes() : 0,
                static_cast<unsigned long long>(SurfaceCache::FCardLookup::TableBytes(N,Index!=nullptr)),
                Timed,Timed ? Sum*1000/Timed : 0.);
            EXPECT(Measure() == Indirect);
            return Run.Pixels;
        };
        const auto Reference = Time(nullptr);
        EXPECT(Time(&Lookup) == Reference);
        // Old bounds cannot be used after an edit. Rebuild and include a
        // radius-free set, which must stay queryable at any distance.
        Objects.back().WorldBoundsExtent[3] = 0;
        Input.back().WorldOrigin[0] = 0;
        RejectLighting();
        EXPECT(Lookup.Build(Objects) && Measure() == Indirect && Run.Pixels == Reference);
        Cache.DepthTolerance = 1.01f;
        const auto Wide = Measure();
        Cache.Lookup = nullptr;
        EXPECT(Measure() == Wide);
        Cache.Cards = {&Card,1};
        Cache.Objects = {&Set,1};
        Cache.DepthTolerance = .01f;
    }
    Light.SurfaceCache = nullptr;

    FShadowProjection Projection;
    Projection.WorldToShadowUv = FVertexObjectData::Identity;
    Projection.WorldToShadowUv[0] = Projection.WorldToShadowUv[5] = .5f;
    Projection.WorldToShadowUv[12] = Projection.WorldToShadowUv[13] = .5f;
    Projection.ShadowViewToClip = FVertexObjectData::Identity;
    Projection.Meta = {0,0,16384,2};
    std::vector<std::uint32_t> Table(VirtualShadow::TableStride,0xc8000000u);
    FVirtualShadows Shadow{{&Projection,1},Table,{},Probe.Pool,1};
    Run.View.Sun = {0,0,1,1};
    Light.SunRadiance = {.5f,.5f,.5f};
    const int Sun = Measure();
    EXPECT(Sun>4);
    {
        // Two otherwise identical captures consume different shadow backends
        // in one graph. The main view remains unshadowed across both orders.
        struct FShadowCaptures final : IRenderFeature
        {
            FLighting Light;
            std::array<FView,2> Views{};
            std::array<const Sh::FVSMRequest*,2> Virtual{};
            std::array<const Sh::FCSMRequest*,2> Cascaded{};
            std::int32_t GetOrder() const noexcept override { return -1; }
            std::string_view GetName() const noexcept override { return "Test.ShadowCaptures"; }
            void OnRecord(const FRenderFrameContext& Ctx) override
            {
                auto& Board=*Ctx.Blackboard;
                const auto* Main=Board.Find<FView>();
                if (!Main) return Ctx.RequestAbort();
                Views.fill(*Main);
                for (auto& View : Views) View.Lighting=&Light;
                Board.Emplace<FCaptures>(FCaptures{Views});
                Board.Emplace<Sh::TShadowRequests<Sh::FVSMTraits>>().Captures=Virtual;
                Board.Emplace<Sh::TShadowRequests<FCSMPolicy>>().Captures=Cascaded;
            }
        } Captures;
        std::array Projections{FVertexObjectData::Identity,FVertexObjectData::Identity};
        Projections[0][12]=2; // use the lit upper-right tile
        const Sh::FCSMRequest Lit{{Probe.Cascade,Projections}};
        const Sh::FVSMRequest Blocked{&Shadow};
        Captures.Light=Light;
        Captures.Light.bRequireShadows=true;
        Captures.Virtual[0]=&Blocked;
        Captures.Cascaded[1]=&Lit;
        // Grid() detaches the diagnostic probe before measuring throughput.
        // Own a fresh readback resource for just these mixed-view graphs.
        FCountProbe Readback;
        EXPECT(Renderer.AttachExternalFeature(&Readback));
        struct FReadGuard
        {
            FRenderer& Owner;
            FCountProbe& Pass;
            ~FReadGuard() { if (!Owner.DetachExternalFeature(&Pass)) Owner.Shutdown(); }
        } ReadGuard{Renderer, Readback};
        EXPECT(Renderer.AttachExternalFeature(&Captures));
        struct FCaptureGuard
        {
            FRenderer& Owner;
            FShadowCaptures& Producer;
            ~FCaptureGuard() { if (!Owner.DetachExternalFeature(&Producer)) Owner.Shutdown(); }
        } CaptureGuard{Renderer,Captures};
        Light.bRequireShadows=true;
        RejectLighting(); // capture packets cannot satisfy the main view
        Light.bRequireShadows=false;
        EXPECT(Measure()==Sun);
        const auto First=Readback.ReadCaptures(Device);
        EXPECT(First[0][1]==0 && First[1][1]>0 && First[1][1]<=0x3c00);
        Captures.Virtual[0]=nullptr;
        RejectLighting(); // one required capture has no packet
        Captures.Virtual[0]=&Blocked;
        Captures.Virtual[1]=&Blocked;
        RejectLighting(); // both backends try to publish capture 1
        Captures.Virtual[0]=nullptr;
        std::swap(Captures.Cascaded[0],Captures.Cascaded[1]);
        EXPECT(Measure()==Sun);
        const auto Second=Readback.ReadCaptures(Device);
        EXPECT(First[0]==Second[1] && First[1]==Second[0]);
    }
    Light.bRequireShadows = true;
    RejectLighting(); // a required main-view sampling packet is absent
    Run.ShadowInput.Prebuilt = &Shadow;
    // Only the sampling-only backend receives a request, with no live map.
    Run.ShadowInput.Mode = FTestShadowInput::EMode::PrebuiltOnly;
    EXPECT(Measure()==0);
    std::ranges::fill(Table,0u);
    EXPECT(Measure()==Sun);
    std::ranges::fill(Table,0xc8000000u);
    Run.ShadowInput.Mode = FTestShadowInput::EMode::Full;
    std::array<FShaderMatrix4,4> Matrices;
    Matrices.fill(FVertexObjectData::Identity);
    Sh::FCascades Csm{Probe.Cascade,Matrices};
    Run.ShadowInput.Cascades=&Csm;
    RejectLighting(); // two independent writers for the same view
    Run.ShadowInput.Prebuilt=nullptr;
    // A valid CSM atlas was published into a different pipeline's output.
    // Even an optional consumer must reject the mismatch, never read it as
    // an absent shadow. The same input works on the next matching graph.
    Light.bRequireShadows=false;
    Run.ShadowInput.Mode = FTestShadowInput::EMode::MismatchedCSM;
    RejectLighting();
    Run.ShadowInput.Mode = FTestShadowInput::EMode::Full;
    EXPECT(Measure()==0);
    Light.bRequireShadows=true;
    Csm.WorldToClip={};
    RejectLighting();
    Csm.WorldToClip=Matrices;
    EXPECT(Measure()==0);
    Csm.Strength=.5f;
    EXPECT(std::abs(2*Measure()-Sun)<=2);
    Csm.Strength=1;
    Matrices[0][12]=2;
    EXPECT(Measure()==Sun);
    Matrices[1][12]=2;
    const auto Filtered=Measure();
    // At x=75.5 / 128 the nine tap columns inside tile 2 are
    // 4,3,5,5,3,5,4,4,5. Exactly seven pass the depth comparison.
    EXPECT(Filtered>0 && Filtered<Sun && std::abs(9*Filtered-7*Sun)<=8);
    Matrices[2][12]=2;
    Matrices[3][12]=-1.14f; // left edge of tile 3 abuts lit texels in tile 2
    EXPECT(Measure()==0);
    Matrices[3][12]=2;
    EXPECT(Measure()==Sun); // no projected coverage
    Run.ShadowInput.Cascades=nullptr;
    Light.bRequireShadows=false;
    CheckSunPenumbra(Run,Light,Probe.Pool,Measure);
    Run.ShadowInput.Prebuilt=&Shadow;
    Light.bRequireShadows=true;
    Shadow.Filter.SourceAngle=std::numeric_limits<float>::quiet_NaN();
    RejectLighting();
    Shadow.Filter.SourceAngle=-.5f;
    RejectLighting();
    Shadow.Filter.SourceAngle=91.f;
    RejectLighting();
    Shadow.Filter={};
    Shadow.Filter.RayLengthScale=-1;
    RejectLighting();
    Shadow.Filter={};
    Shadow.Filter.LocalSourceRadius=std::numeric_limits<float>::infinity();
    RejectLighting();
    Shadow.Filter={};
    Shadow.PageTable=std::span(Table).first(16384);
    RejectLighting(); // truncated mip chain
    std::array Twin{Projection,Projection};
    Twin[1].Meta[0]=16384; // overlaps the first projection's low-resolution pages
    std::vector<std::uint32_t> Adjacent(VirtualShadow::TableStride*2,0xc8000000u);
    Shadow.PageTable=Adjacent;
    Shadow.Projections=Twin;
    Shadow.SunLevels=2;
    RejectLighting();
    Twin[1].Meta[0]=VirtualShadow::TableStride;
    Twin[1].WorldToShadowUv[10]=0; // singular depth transform
    RejectLighting();
    Twin[1].WorldToShadowUv[10]=-1; // reversed light basis across levels
    RejectLighting();
    Twin[1].WorldToShadowUv=Projection.WorldToShadowUv;
    EXPECT(Measure()==0);
    Shadow.PageTable=Table;
    Shadow.Projections={&Projection,1};
    Shadow.SunLevels=1;
    EXPECT(Measure()==0);
    Shadow.Filter.Rays = 3;
    Shadow.Filter.RayNear = .01f;
    EXPECT(Measure()==0); // The full cone remains behind the 0.75 blocker.
    Shadow.Filter.Rays = 0;
    std::ranges::fill(Table,0u);
    EXPECT(Measure()==Sun);
    std::ranges::fill(Table,0xc8000000u);
    Shadow.SunLevels = 0;
    Run.View.Sun[3] = 0;
    Lights.front().Radiance.fill(.5f);
    Lights.front().ShadowProjection = 1;
    Lights.front().Type = ELocalLight::Spot;
    Projection.Meta[3]=8;
    Projection.LightParams={.18f,0,1.5f,3};
    Light.Lights = {Lights.data(),1};
    Projection.Meta[3]=4; // incomplete cube and wrong emitter kind
    RejectLighting();
    Projection.Meta[3]=8;
    EXPECT(Measure()==0);
    Cache.DepthTolerance = .4f;
    Light.SurfaceCache = &Cache;
    EXPECT(Measure()==Indirect);
    EXPECT(Device.GetCounters().ValidationErrors==0);
    std::printf("GPUDriven lighting max_overlap=%u candidates=%u merges=%u single=%d sky=%d card=%d sun=%d csm_pcf=%d fog=%d sunfog=%d\n",
        Overlap,Candidates,Merges,Single,Sky,Indirect,Sun,Filtered,Fog,SunFog);
}
