// Copyright (c) 2026 Maho Engine contributors.
// Included inside the GPUDriven integration host after FRun.
#pragma once

namespace LiveShadowTest
{
constexpr std::uint32_t Receiver = 1, Leaf = 2, Glass = 4, Distant = 8, Patch = 16, Solid = 32;

// Only the green receiver is in the camera mask. At radius 16 each sun
// page spans half a metre. The receiver crosses both page axes. A small
// solid patch fits strictly inside just one of the four requested pages.
std::shared_ptr<const FScene> MakeScene()
{
    FMeshAssetMeta Meta;
    Meta.BoundsMin[0] = -.36f;
    Meta.BoundsMax[0] = .36f;
    Meta.BoundsMin[1] = -.4f;
    Meta.BoundsMax[1] = .4f;
    Meta.BoundingRadius = .54f;
    Meta.MaterialSlots = {{"Surface", Right}};
    Meta.Lods = {{0, 4, 6, 0, 1.f, {{0, 6, 0}}}};
    auto Quad = MakeMesh<FStaticMeshLodPayload>(false);
    for (auto& V : Quad.Vertices)
    {
        V.UV0[0] = V.Position[0] > 0 ? 1.f : 0.f;
        V.UV0[1] = .5f;
    }
    std::vector<FRenderProxy> Objects;
    const auto Add = [&](std::uint32_t Layer, FAssetGuid Material, FVec3 Center, float Scale = 1)
    {
        FStaticMeshProxy Shape{Mesh};
        EXPECT(Shape.OverrideMaterials.SetMaterial(0, Material));
        auto& P = Objects.emplace_back();
        P.Object = Objects.size();
        P.Payload = Shape;
        P.VisibilityMask = Layer;
        P.RelativePosition = Center;
        P.Scale = {Scale,Scale,1};
        P.RelativeWorldAabb = FAabb3::FromCenterExtent(Center,{.36f*Scale,.4f*Scale,.001f});
    };
    Add(Receiver, Right, {0,0,.5f});
    Add(Leaf, Left, {0,0,.75f});
    Add(Glass, Coarse, {0,0,.8f});
    Add(Distant, Override, {5,5,.75f});
    Add(Patch, Override, {-.18f,.2f,.85f}, .25f);
    Add(Solid, Override, {0,0,.9f});
    const FMeshSource Source{Mesh,0,&Meta,{&Quad,1},{}};
    const auto Backend = CreateBackend();
    EXPECT(Backend);
    std::string Error;
    auto Scene = Backend->Build({Publish(Objects),{&Source,1},{},{},{},Materials},Error);
    if (!Scene) std::fprintf(stderr,"Live shadow scene: %s\n",Error.c_str());
    EXPECT(Scene && Scene->Candidates.size()==Objects.size());
    return Scene;
}

struct FSnapshot
{
    std::array<std::uint32_t,16> Counts{};
    // Two rows straddling the origin in the first directional clipmap.
    std::array<std::uint32_t,4> Pages{};
    unsigned Published() const
    {
        return static_cast<unsigned>(std::ranges::count_if(Pages,[](auto X) { return (X & 0x80000000u)!=0; }));
    }
};
static_assert(sizeof(FSnapshot)==80);

struct FProbe final : IRenderFeature
{
    std::array<std::unique_ptr<VirtualShadow::ILiveShadowMap>,3> Maps;
    FRHIBufferDesc Desc{sizeof(FSnapshot),ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,"Test.LiveShadow"};
    FRHIBufferHandle Readback{};
    bool Declared = false, Capture = true;
    enum class EReject { None, Abort, Admission } Reject = EReject::None;
    std::string_view GetName() const noexcept override { return "Test.LiveShadow"; }
    std::int32_t GetOrder() const noexcept override { return 602; }
    bool OnAttach(const FRenderContext& Context) override
    {
        constexpr std::array<VirtualShadow::FLiveConfig,3> Configs{{{2,16},{1,16},{2,1}}};
        std::string Error;
        try
        {
            for (unsigned I=0; I<Maps.size(); ++I)
            {
                Maps[I] = VirtualShadow::CreateLive(Context,Configs[I],Error);
                if (!Maps[I])
                {
                    std::fprintf(stderr,"Live shadow provider %u: %s\n",I,Error.c_str());
                    OnDetach(Context);
                    return false;
                }
            }
            Readback = Context.RHI->CreateBuffer(Desc);
            if (Readback.IsValid()) return true;
            OnDetach(Context);
            return false;
        }
        catch (...) { OnDetach(Context); throw; }
    }
    void OnDetach(const FRenderContext& Context) noexcept override
    {
        if (Readback.IsValid()) Context.RHI->DestroyBuffer(Readback);
        Readback = {};
        for (auto& Map : Maps) if (Map) { Map->Shutdown(); Map.reset(); }
    }
    void OnDeviceFault() noexcept override
    {
        Readback = {};
        for (auto& Map : Maps) if (Map) { Map->OnDeviceFault(); Map.reset(); }
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Out = Ctx.Blackboard->Find<FOutput>();
        const auto* View = Ctx.Blackboard->Find<FView>();
        if (!Out || !View) return Ctx.RequestAbort();
        const auto Counts = Out->LiveShadow.Counters, Table = Out->LiveShadow.Shadows.GraphPageTable;
        if (!View->LiveShadows)
        {
            if (Counts.IsValid() || Table.IsValid()) Ctx.RequestAbort();
            return;
        }
        if (!Counts.IsValid() || !Table.IsValid()) return Ctx.RequestAbort();
        Declared = true;
        if (Reject==EReject::Abort) return Ctx.RequestAbort();
        if (Reject==EReject::Admission)
        {
            if (!Ctx.Builder.OnSlotReady([] { return false; })) Ctx.RequestAbort();
            return;
        }
        if (!Capture) return;
        const auto Dst = Ctx.Builder.ImportExternalBuffer(Desc.DebugName,Readback,Desc,ERHIBufferState::TransferDst);
        if (!Dst.IsValid() || !Ctx.Builder.AddPass("Test.CopyLiveShadow",[=](IRDGPassBuilder& Pass)->FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Counts,ERHIBufferState::TransferSrc)
                || !Pass.ReadBuffer(Table,ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Dst,ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                const auto Target = C.GetRHIBuffer(Dst);
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Counts),Target,64);
                constexpr auto N = VirtualShadow::RootPages;
                for (unsigned I=0; I<2; ++I)
                {
                    const auto At = (N/2-1+I)*N + N/2-1;
                    C.CommandList.CopyBuffer(C.GetRHIBuffer(Table),Target,8,At*4ull,64+I*8ull);
                }
            };
        },ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
};
} // namespace LiveShadowTest

void TestLiveShadows(FRun& Run)
{
    namespace Test = LiveShadowTest;
    auto& Renderer = Run.Assets.Renderer;
    auto& Device = Run.Assets.Device;
    EXPECT(!Run.Assets.Attached && !Run.Assets.Probe);
    std::optional<FGPUDrivenRenderFeature> Feature;
    FAssets Owned{Device,Renderer};
    auto& Image = Owned.Albedo;
    Image.Desc = {4,1,1,ERHIFormat::R8G8B8A8_UNorm,
        ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst,"Test.LeafAlpha"};
    Image.Texture = Device.CreateTexture(Image.Desc);
    constexpr FPixel Full{255,255,255,255}, Hole{255,255,255,0};
    constexpr std::array Texels{Full,Full,Hole,Hole};
    EXPECT(Image.Texture.IsValid() && Device.UploadTextureBlocking(Image.Texture,std::as_bytes(std::span(Texels))));
    Image.BindlessIndex = Device.RegisterBindlessTexture(Image.Texture);
    EXPECT(Image.BindlessIndex != KInvalidBindlessIndex);
    std::vector<FSurface> Surfaces{{Left,{1,1,1,1},Image},{Right,{0,1,0,1}},
        {Override,{1,0,0,1}},{Coarse,{1,1,1,.9f}},{Ground,{1,1,1,1}}};
    Surfaces[0].Blend = ESurfaceBlend::Masked;
    Surfaces[0].UVScaleOffset = {-1,1,1,0}; // flip the hole to the left of the screen
    Surfaces[3].Blend = ESurfaceBlend::Translucent;
    Feature.emplace(Surfaces);
    EXPECT(Renderer.AttachExternalFeature(&*Feature));
    Owned.Attached = &*Feature;
    WaitForPrograms(*Feature,*Renderer.GetMaterial());

    const auto Scene = Test::MakeScene();
    const auto Casters = [&](std::uint32_t Mask)
    {
        std::string Error;
        const auto Before = Device.GetCounters();
        auto Geometry = CreateShadowCasters(Device.ResourceAccess(),*Scene,Surfaces,Mask,Error);
        if (!Geometry) std::fprintf(stderr,"Live shadow casters: %s\n",Error.c_str());
        EXPECT(Geometry && Before.Readbacks == Device.GetCounters().Readbacks
            && Before.BlockingUploads == Device.GetCounters().BlockingUploads);
        return Geometry;
    };
    constexpr auto Base = Test::Leaf | Test::Glass | Test::Distant;
    const auto Original = Casters(Base);
    const auto Edited = Casters(Base | Test::Patch);
    const auto Opaque = Casters(Test::Solid);
    const auto Overflow = Casters(Base | Test::Solid);
    const auto Glass = Casters(Test::Glass);
    {
        std::string Error;
        auto Invalid = Surfaces;
        Invalid[0].Albedo.BindlessIndex = KInvalidBindlessIndex;
        EXPECT(!CreateShadowCasters(Device.ResourceAccess(),*Scene,Invalid,Test::Leaf,Error) && !Error.empty());
        auto Damaged = *Scene;
        Damaged.Indices[0] = UINT32_MAX;
        EXPECT(!CreateShadowCasters(Device.ResourceAccess(),Damaged,Surfaces,Test::Leaf,Error) && !Error.empty());
        FRDGBuilder Draft(*Renderer.GetRDG());
        auto& Graph = Draft.View();
        VirtualShadow::FPageGeometry Packet;
        EXPECT(Original->Import(Graph,Packet));
        EXPECT(Packet.IndexCount==12 && Packet.Textures.size()==1);
        EXPECT(Glass->Import(Graph,Packet));
        EXPECT(!Packet.ClusterCount && !Packet.IndexCount && Packet.Textures.empty() && !Packet.Indices.IsValid());
        Draft.Abort();
    }
    Test::FProbe Probe;
    EXPECT(Renderer.AttachExternalFeature(&Probe));
    struct FGuard
    {
        FRun& Host;
        Test::FProbe& Pass;
        ~FGuard()
        {
            Host.View = {};
            if (!Host.Assets.Renderer.DetachExternalFeature(&Pass)) Host.Assets.Renderer.Shutdown();
        }
    } Guard{Run,Probe};

    FLighting Light;
    Light.Camera = {0,0,1.5f};
    Light.SunRadiance.fill(.5f);
    FLiveShadows Shadows;
    Shadows.Provider = Probe.Maps[0].get();
    Shadows.Casters = Original.get();
    Shadows.NearRadius = 16;
    Shadows.DepthScale = 2;
    Shadows.Levels = 1;
    Shadows.Dilation = 0;
    Shadows.Revision = 1;
    Run.View = {};
    Run.View.Scene = Scene;
    Run.View.Sun = {0,0,1,1};
    Run.View.Lighting = &Light;
    const auto Sample = [&](std::uint32_t Mask = Test::Receiver)
    {
        Probe.Declared = false;
        const auto Before = Device.GetCounters();
        const auto Submitted = Run.Enqueue(Mask,1,0);
        EXPECT(Renderer.WaitForSubmissions() && Submitted.GetStatus()==ERDGSubmitStatus::Accepted);
        EXPECT(Probe.Declared == bool(Run.View.LiveShadows));
        if (Probe.Declared)
        {
            EXPECT(Shadows.Provider->Observe(Submitted));
            EXPECT(!Shadows.Provider->Observe(Submitted));
        }
        const auto After = Device.GetCounters();
        EXPECT(After.Readbacks == Before.Readbacks && After.BlockingUploads == Before.BlockingUploads);
        // Nothing on the render path consumes feedback on the CPU. The test
        // synchronizes only after the graph has produced its final lighting.
        Run.Read(Submitted.Slot);
        Test::FSnapshot Result;
        if (Probe.Declared) EXPECT(Device.ReadbackBuffer(Probe.Readback,std::as_writable_bytes(std::span(&Result,1))));
        EXPECT(Device.GetCounters().ValidationErrors == 0);
        return Result;
    };
    const auto Samples = [&]
    {
        std::array<unsigned,4> Values{};
        for (unsigned I=0; I<4; ++I)
        {
            const auto X = (I&1) ? Side/2+12u : Side/2-12u;
            const auto Y = (I&2) ? Side/2+12u : Side/2-12u;
            Values[I] = std::to_integer<unsigned>(Run.Pixels[(Y*Side+X)*4+1]);
        }
        return Values;
    };
    Sample();
    const auto Bright = Samples();
    EXPECT(std::ranges::all_of(Bright,[](auto V){ return V>4; }));
    Run.View.LiveShadows = &Shadows;
    EXPECT(Sample(0).Counts[1] == 0);
    const auto Cold = Sample();
    const auto Lit = Samples();
    EXPECT(Cold.Counts[1]==4 && Cold.Counts[2]==0 && Cold.Counts[3]==4 && Cold.Published()==4);
    EXPECT(!Cold.Counts[4] && !Cold.Counts[5]);
    for (unsigned I=0; I<4; ++I) EXPECT((Cold.Pages[I]&0xfffffu)==((I/2)*1024u+I%2));
    // Neither the distant opaque quad nor the full-screen glass may
    // generate a draw. One masked section covers all four sun pages.
    EXPECT(Cold.Counts[0]==4 && Cold.Counts[6]==4 && Cold.Counts[7]==8);
    EXPECT(Lit[0]==Bright[0] && !Lit[1] && Lit[2]==Bright[2] && !Lit[3]);
    const auto Hit = Sample();
    EXPECT(Hit.Counts[2]==4 && !Hit.Counts[0] && !Hit.Counts[3] && !Hit.Counts[6] && !Hit.Counts[7]);
    EXPECT(Hit.Published()==4 && Samples()==Lit);
    for (unsigned I=0; I<4; ++I) EXPECT((Hit.Pages[I]&0xfffffu)==(Cold.Pages[I]&0xfffffu));
    // Scrolling by a complete page changes virtual addresses, not the
    // physical identities of the visible world tiles. The camera also
    // changes the BRDF, so only compare illumination after scrolling back.
    Light.Camera[0] = .5f;
    const auto Scroll = Sample();
    EXPECT(Scroll.Counts[2]==4 && !Scroll.Counts[0] && !Scroll.Counts[3] && Scroll.Published()==2);
    Light.Camera[0] = 0;
    EXPECT(Sample().Counts[2]==4 && Samples()==Lit);

    const VirtualShadow::FBounds Area{{-.28f,.09f,.8f},{-.08f,.31f,.9f}};
    Shadows.Invalidate = {&Area,1};
    Shadows.Casters = Edited.get();
    const auto Patch = Sample();
    const auto Darker = Samples();
    EXPECT(Patch.Counts[2]==3 && Patch.Counts[3]==1 && Patch.Published()==4);
    EXPECT(Patch.Counts[0]==2 && Patch.Counts[6]==2 && Patch.Counts[7]==4);
    EXPECT((Darker[0]==0) != (Darker[2]==0));
    EXPECT((Darker[0]==Lit[0] || Darker[2]==Lit[2]) && !Darker[1] && !Darker[3]);
    Shadows.Casters = Original.get();
    const auto Removed = Sample();
    EXPECT(Removed.Counts[2]==3 && Removed.Counts[3]==1 && Removed.Counts[0]==1 && Samples()==Lit);
    Shadows.Invalidate = {};
    EXPECT(Sample().Counts[2]==4 && Samples()==Lit);

    // A missing physical page must remain unshadowed. Its three peers
    // must not alias the only available tile.
    Shadows.Provider = Probe.Maps[1].get();
    Shadows.Casters = Opaque.get();
    const auto Small = Sample();
    const auto Limited = Samples();
    EXPECT((Small.Pages[0]&0x80000000u)!=0);
    EXPECT(Small.Counts[1]==4 && Small.Counts[4]==3 && Small.Counts[3]==1 && Small.Published()==1);
    EXPECT(std::ranges::count(Limited,0u)==1);
    for (unsigned I=0; I<4; ++I) EXPECT(!Limited[I] || Limited[I]==Bright[I]);

    // Two caster commands per page with a one-command budget. Even if a
    // command was emitted, no partially populated page can be sampled or
    // revived as a cache hit on the next submission.
    Shadows.Provider = Probe.Maps[2].get();
    Shadows.Casters = Overflow.get();
    for (unsigned I=0; I<2; ++I)
    {
        const auto Cut = Sample();
        EXPECT(Cut.Counts[0]<=1 && Cut.Counts[1]==4 && !Cut.Counts[2] && Cut.Counts[3]==4);
        EXPECT(!Cut.Counts[4] && Cut.Counts[5]==4 && Cut.Counts[6]==8 && !Cut.Published());
        EXPECT(Samples()==Bright);
    }

    Shadows.Provider = Probe.Maps[0].get();
    Shadows.Casters = Opaque.get();
    const auto Reject = [&](Test::FProbe::EReject Failure, bool Declared)
    {
        Probe.Declared = false;
        Probe.Reject = Failure;
        const auto Number = Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(Number).Frame==Number);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}));
        EXPECT(Probe.Declared==Declared);
        Probe.Reject = Test::FProbe::EReject::None;
    };
    Shadows.DepthBias = -1.f;
    Reject(Test::FProbe::EReject::None,false);
    Shadows.DepthBias = 1.f/65536.f;
    Shadows.Dilation = 2;
    Reject(Test::FProbe::EReject::None,false);
    Shadows.Dilation = 0;
    ++Shadows.Revision;
    Reject(Test::FProbe::EReject::Abort,true);
    Reject(Test::FProbe::EReject::Admission,true);
    const auto Restored = Sample();
    EXPECT(Restored.Pages==Cold.Pages);
    EXPECT(Restored.Counts[3]==4 && !Restored.Counts[2] && Restored.Published()==4);
    EXPECT((Samples()==std::array<unsigned,4>{}));
    // Clearing previously opaque pages is required even when filtering
    // translucent objects left no caster commands in the current graph.
    Shadows.Casters = Glass.get();
    ++Shadows.Revision;
    const auto Empty = Sample();
    EXPECT(Empty.Counts[3]==4 && !Empty.Counts[0] && !Empty.Counts[6] && Samples()==Bright);
    FVisibility Resolve;
    Run.View.Visibility = &Resolve;
    Shadows.Casters = Original.get();
    ++Shadows.Revision;
    const auto Resolved = Sample();
    EXPECT(Resolved.Counts[1]==4 && Resolved.Counts[0]==4 && Samples()==Lit);
    Run.View.Visibility = nullptr;

    // Drive multiple in-flight graphs without counter copies, host reads
    // or waits between submissions. Verify the retired image only once.
    Shadows.Revision = 0;
    Shadows.Casters = Original.get();
    Probe.Capture = false;
    const auto Submit = [&]
    {
        const auto G = Run.Enqueue(Test::Receiver,1,0);
        (void)Shadows.Provider->Observe(G);
        return G;
    };
    constexpr unsigned Warmup=72, Frames=32;
    for (unsigned I=0; I<Warmup; ++I) Submit();
    EXPECT(Renderer.WaitForSubmissions());
    FRHIResourceInspectStats Before{},After{};
    Device.GetResourceInspectStats(Before);
    const auto Initial = Renderer.GetRDG()->GetTransientStats();
    const auto Counters = Device.GetCounters();
    std::array<FRDGExecution,Frames> Graphs;
    const auto Start = std::chrono::steady_clock::now();
    for (auto& G : Graphs) G = Submit();
    EXPECT(Renderer.WaitForSubmissions());
    const auto Us = std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-Start).count()/Frames;
    Device.GetResourceInspectStats(After);
    Run.CheckSteady("live-vsm",Before,After,Initial,Renderer.GetRDG()->GetTransientStats(),Counters,Graphs);
    Run.Read(Graphs.back().Slot);
    EXPECT(Samples()==Lit && !Device.GetCounters().ValidationErrors && !Device.GetCounters().ValidationWarnings);
    std::printf("GPUDriven live VSM requested=%u hits=%u partial_redraw=%u misses=%u graphs=%u cpu_submit_avg_us=%.2f\n",
                Cold.Counts[1],Hit.Counts[2],Patch.Counts[3],Small.Counts[4],Frames,Us);
}
