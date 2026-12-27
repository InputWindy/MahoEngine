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

    std::string_view GetName() const noexcept override { return "GPUDriven.TestLighting"; }
    std::int32_t GetOrder() const noexcept override { return 602; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        std::array<std::uint32_t,128*128> Depth{};
        Depth.fill(0x3f400000u); // Reverse depth 0.75
        std::array<float,16*16> Atlas{};
        // Top left is blocked, top right lit, bottom left straddles a
        // vertical blocker, bottom right blocked. No adjacent tile bleed.
        for (unsigned Y=0; Y<16; ++Y)
        for (unsigned X=0; X<16; ++X)
            Atlas[Y*16+X]=(Y<8 ? X>=8 : X>=4 && X<8) ? .75f : .25f;
        Cascade.Desc={16,16,1,ERHIFormat::R32_SFloat,ERHITextureUsage::TransferDst|ERHITextureUsage::Sampled,"Test.Cascade"};
        Pool.Desc = {128,128,1,ERHIFormat::R32_UInt, ERHITextureUsage::TransferDst | ERHITextureUsage::Sampled, "Test.PhysicalShadow"};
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
        FView& View;
        ~FGuard()
        {
            View = {};
            if (!Owner.DetachExternalFeature(&Pass)) Owner.Shutdown();
        }
    } Guard{Renderer, Probe, Run.View};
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
    Light.Shadows = &Shadow;
    std::array<FShaderMatrix4,4> Matrices;
    Matrices.fill(FVertexObjectData::Identity);
    FSunCascades Csm{Probe.Cascade,Matrices};
    Light.Cascades=&Csm;
    RejectLighting(); // ambiguous receiver
    Light.Shadows=nullptr;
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
    Light.Cascades=nullptr;
    Light.Shadows=&Shadow;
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
    EXPECT(Measure()==0);
    Shadow.PageTable=Table;
    Shadow.Projections={&Projection,1};
    Shadow.SunLevels=1;
    EXPECT(Measure()==0);
    Shadow.Rays = 3;
    Shadow.RayNear = .01f;
    EXPECT(Measure()==0); // The full cone remains behind the 0.75 blocker.
    Shadow.Rays = 0;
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
