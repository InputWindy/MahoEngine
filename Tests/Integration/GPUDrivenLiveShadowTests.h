// Copyright (c) 2026 Maho Engine contributors.
// Included inside the GPUDriven integration host after FRun.
#pragma once

namespace LiveShadowTest
{
constexpr std::uint32_t Receiver = 1, Leaf = 2, Glass = 4, Distant = 8, Patch = 16, Solid = 32,
    Behind = 64, DeepReceiver = 128;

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
    Add(Behind, Override, {0,0,-5.f});
    Add(DeepReceiver, Right, {0,0,-10.f});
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
    std::array<std::uint32_t,20> Counts{};
    // Two rows straddling the origin in the first directional clipmap.
    std::array<std::uint32_t,4> Pages{};
    unsigned Published() const
    {
        return static_cast<unsigned>(std::ranges::count_if(Pages,[](auto X) { return (X & 0x80000000u)!=0; }));
    }
};
static_assert(sizeof(FSnapshot)==96);

// A project can specialize the traits without changing the backend.
// Its blackboard key differs from that of the default VSM producer.
struct FProjectVSMTraits : Sh::FVSMTraits
{
    static constexpr std::string_view Name = "Test.ProjectVSM";
};

struct FProbe final : IRenderFeature
{
    std::array<std::unique_ptr<VirtualShadow::ILiveShadowMap>,3> Maps;
    FRHIBufferDesc Desc{sizeof(FSnapshot)+sizeof(FSnapshot::Counts),ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,"Test.LiveShadow"};
    FRHIBufferHandle Readback{};
    bool Declared = false, Capture = true;
    enum class EReject { None, Abort, Admission } Reject = EReject::None;
    std::string_view GetName() const noexcept override { return "Test.LiveShadow"; }
    std::int32_t GetOrder() const noexcept override { return 602; }
    bool OnAttach(const FRenderContext& Context) override
    {
        const std::array<VirtualShadow::FLiveConfig,3> Configs{{{2,16},{1,16},{2,1}}};
        std::string Error;
        try
        {
            auto Reduced = *Context.Caps;
            Reduced.Raw.MaxVertexClipDistances = 3;
            auto Unsupported = Context;
            Unsupported.Caps = &Reduced;
            EXPECT(!VirtualShadow::CreateLive(Unsupported,Configs[0],Error)
                && Error.find("clip distances")!=std::string::npos);
            Error.clear();
            static_assert(VirtualShadow::LivePushConstantBytes == 84);
            Reduced = *Context.Caps;
            Reduced.Raw.MaxPushConstantBytes = VirtualShadow::LivePushConstantBytes - 1;
            EXPECT(!VirtualShadow::CreateLive(Unsupported,Configs[0],Error) && !Error.empty());
            auto Bad = Configs[0];
            Bad.Silhouettes.Programs.push_back({"offset.x = time;", {}, 0});
            Error.clear();
            EXPECT(!VirtualShadow::CreateLive(Context,Bad,Error) && Error.find("silhouette")!=std::string::npos);
            Error.clear();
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
        const auto* Inputs = Ctx.Blackboard->Find<Sh::TShadowRequests<Sh::FVSMTraits>>();
        const auto* Plain = Ctx.Blackboard->Find<Sh::TShadowRequests<Sh::FUntexturedVSMTraits>>();
        const auto* Project = Ctx.Blackboard->Find<Sh::TShadowRequests<FProjectVSMTraits>>();
        const auto* Main = Project ? Project->Main : Inputs ? Inputs->Main : Plain ? Plain->Main : nullptr;
        const auto* Out = Ctx.Blackboard->Find<Sh::FVSMFeedback>();
        if (!Main || !Main->Live)
        {
            if (Out) Ctx.RequestAbort();
            return;
        }
        if (!Out) return Ctx.RequestAbort();
        const auto Counts = Out->Main.Counters, Table = Out->Main.PageTable;
        if (!Counts.IsValid() || !Table.IsValid()) return Ctx.RequestAbort();
        FRDGBufferHandle CaptureCounts{};
        const auto Captures = Project ? Project->Captures.size() : Inputs ? Inputs->Captures.size() : 0;
        if (Captures)
        {
            if (Captures!=1 || Out->Captures.size()!=1) return Ctx.RequestAbort();
            CaptureCounts=Out->Captures[0].Counters;
            const auto CaptureTable=Out->Captures[0].PageTable;
            if (!CaptureCounts.IsValid() || CaptureCounts==Counts
                || !CaptureTable.IsValid() || CaptureTable==Table) return Ctx.RequestAbort();
        }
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
                || (CaptureCounts.IsValid() && !Pass.ReadBuffer(CaptureCounts,ERHIBufferState::TransferSrc))
                || !Pass.ReadBuffer(Table,ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Dst,ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                const auto Target = C.GetRHIBuffer(Dst);
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Counts),Target,sizeof(FSnapshot::Counts));
                if (CaptureCounts.IsValid())
                    C.CommandList.CopyBuffer(C.GetRHIBuffer(CaptureCounts),Target,sizeof(FSnapshot::Counts),0,sizeof(FSnapshot));
                constexpr auto N = VirtualShadow::RootPages;
                for (unsigned I=0; I<2; ++I)
                {
                    const auto At = (N/2-1+I)*N + N/2-1;
                    C.CommandList.CopyBuffer(C.GetRHIBuffer(Table),Target,8,At*4ull,offsetof(FSnapshot,Pages)+I*8ull);
                }
            };
        },ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
};

struct FCountedCasters final : Sh::IVirtualCasters
{
    Sh::IVirtualCasters& Source;
    mutable unsigned Imports = 0;
    mutable unsigned Clusters = 0, Groups = 0;
    VirtualShadow::FPageGeometry::FTransition Transition{};
    enum class EMode { Original, Linear, Invalid } Mode = EMode::Original;
    explicit FCountedCasters(Sh::IVirtualCasters& Value) : Source(Value) {}

    void OnDeviceFault() noexcept override { Source.OnDeviceFault(); }
    bool Import(FRDGGraphView& G, VirtualShadow::FPageGeometry& Out) const override
    {
        ++Imports;
        if (!Source.Import(G,Out)) return false;
        if (Transition.From) Out.Transition=Transition;
        Clusters=Out.ClusterCount;
        Groups=Out.ClusterGroupCount;
        if (Mode==EMode::Linear) Out.ClusterGroupCount=0;
        if (Mode==EMode::Invalid) ++Out.ClusterGroupCount;
        return true;
    }
};

// Register the main and capture requests together before the geometry pass.
// Each camera owns a page cache but they share the same caster snapshot.
struct FSharedViews final : IRenderFeature
{
    FView Capture;
    Sh::FLiveVSM Primary, Secondary;
    Sh::FVSMRequest MainRequest{nullptr,&Primary}, CaptureRequest{nullptr,&Secondary};
    std::array<const Sh::FVSMRequest*,1> CaptureRequests{&CaptureRequest};
    std::string_view GetName() const noexcept override { return "Test.SharedCasters"; }
    std::int32_t GetOrder() const noexcept override { return -1; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& Board=*Ctx.Blackboard;
        const auto* View=Board.Find<FView>();
        if (!View) return Ctx.RequestAbort();
        Capture=*View;
        Board.Emplace<FCaptures>(FCaptures{{&Capture,1}});
        auto& Requests=Board.Emplace<Sh::TShadowRequests<FProjectVSMTraits>>();
        Requests.Main=&MainRequest;
        Requests.Captures=CaptureRequests;
    }
};

#include "GPUDrivenShadowAdapterTests.h"
} // namespace LiveShadowTest

void TestLiveShadows(FRun& Run)
{
    namespace Test = LiveShadowTest;
    auto& Renderer = Run.Assets.Renderer;
    auto& Device = Run.Assets.Device;
    EXPECT(!Run.Assets.Attached && !Run.Assets.Probe);
    std::optional<FGeometry> Feature;
    FAssets Owned{Device,Renderer};
    auto& Image = Owned.Albedo;
    Image.Desc = {4,1,1,ERHIFormat::R8G8B8A8_UNorm,
        ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst,"Test.LeafAlpha"};
    Image.Texture = Device.CreateTexture(Image.Desc);
    constexpr FPixel Full{255,255,255,255}, Hole{255,255,255,0};
    const auto Texels = BakeSurfaceCoverage(4,1,std::array{Full,Full,Full,Full},
        [](float U, float, const auto&) { return U < .5f ? 1.f : 0.f; });
    EXPECT(Texels && (*Texels)[1]==Full && (*Texels)[2]==Hole);
    EXPECT(Image.Texture.IsValid() && Device.UploadTextureBlocking(Image.Texture,std::as_bytes(std::span(*Texels))));
    Image.BindlessIndex = Device.RegisterBindlessTexture(Image.Texture, ERHISamplerType::LinearClamp);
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
        auto Geometry = CreateVirtualCasters(Device.ResourceAccess(),{*Scene,Surfaces,Mask},Error);
        if (!Geometry) std::fprintf(stderr,"Live shadow casters: %s\n",Error.c_str());
        EXPECT(Geometry && Before.Readbacks == Device.GetCounters().Readbacks
            && Before.BlockingUploads == Device.GetCounters().BlockingUploads);
        return Geometry;
    };
    constexpr auto Base = Test::Leaf | Test::Glass | Test::Distant;
    const auto Original = Casters(Base);
    const auto Edited = Casters(Base | Test::Patch);
    const auto Behind = Casters(Test::Behind);
    const auto Opaque = Casters(Test::Solid);
    const auto Overflow = Casters(Base | Test::Solid);
    const auto Glass = Casters(Test::Glass);
    std::unique_ptr<Sh::IVirtualCasters> Nano, Authored, Scaled;
    {
        // Two exact representations of the same masked quad. The transition
        // equals one level-zero shadow texel, independent of camera LOD.
        const auto Leaf = std::ranges::find(Scene->Candidates,Test::Leaf,&FCandidate::VisibilityMask);
        EXPECT(Leaf!=Scene->Candidates.end());
        const auto Id = static_cast<std::uint32_t>(Leaf-Scene->Candidates.begin());
        FNanoMeshAsset A;
        A.Positions={{-.36f,-.4f,0},{.36f,-.4f,0},{.36f,.4f,0},{-.36f,.4f,0},{0,0,0}};
        A.UV0={{0,.5f},{1,.5f},{1,.5f},{0,.5f},{.5f,.5f}};
        A.Indices={0,1,4,1,2,4,2,3,4,3,0,4,0,1,2,0,2,3};
        A.Clusters.resize(2);
        A.Clusters[0].IndexCount=12;
        A.Clusters[0].GroupId=0;
        A.Clusters[0].ParentError=1.f/256;
        auto& Root=A.Clusters[1];
        Root.FirstIndex=12;
        Root.IndexCount=6;
        Root.SelfError=1.f/256;
        Root.LodLevel=1;
        Root.GeneratingGroupId=0;
        const std::array Parts{FNanoSection{Id,&A},FNanoSection{Id,&A}};
        std::string Error;
        const auto Build = [&](const FScene& Data)
        {
            return CreateVirtualCasters(Device.ResourceAccess(),{Data,Surfaces,Test::Leaf},Error,
                std::span(Parts).first(1),1);
        };
        auto Invisible = Surfaces;
        Invisible[0].Albedo = {};
        Invisible[0].Color.W = 0;
        EXPECT(CreateVirtualCasters(Device.ResourceAccess(),{*Scene,Invisible,Test::Leaf},Error,
            std::span(Parts).first(1)));
        Nano=Build(*Scene);
        EXPECT(Nano && Error.empty());
        auto Data=*Scene;
        Data.Objects[Leaf->Draw.ObjectIndex].World[10]=2;
        Scaled=Build(Data);
        EXPECT(Scaled && Error.empty());
        EXPECT(!CreateVirtualCasters(Device.ResourceAccess(),{Data,Surfaces,Test::Leaf},Error,Parts));
        EXPECT(!CreateVirtualCasters(Device.ResourceAccess(),{Data,Surfaces,Test::Solid},Error,Parts));
        Root.SelfError*=2;
        EXPECT(!Build(Data));
        Root.SelfError/=2;
        A.Indices.back()=99;
        EXPECT(!Build(Data));
        A.Indices.back()=3;
        Root.GeneratingGroupId=KNanoMeshInvalidGroup;
        EXPECT(!Build(Data));
        Root.GeneratingGroupId=0;
        A.UV0.clear();
        EXPECT(!Build(Data));

        auto& High=Data.Candidates[Id];
        const auto BuildAuthored = [&]()
        {
            return CreateVirtualCasters(Device.ResourceAccess(),{Data,Surfaces,Test::Leaf},Error);
        };
        High.HalfSize[3]=.5f;
        EXPECT(!BuildAuthored());
        High.HalfSize[3]=std::numeric_limits<float>::max();
        High.Center[3]=.5f;
        EXPECT(!BuildAuthored());
        auto Low=*Leaf;
        Low.HalfSize[3]=.5f;
        Low.IndexCount=3;
        auto& Batch=Data.Batches[Low.Batch];
        EXPECT(Batch.First+Batch.Count==Data.Candidates.size());
        ++Batch.Count;
        Data.Candidates.push_back(Low);
        Authored=BuildAuthored();
        EXPECT(Authored && Error.empty());
        auto& CoarseSection=Data.Candidates.back();
        for (const float Edge : {.4f,.6f})
        {
            CoarseSection.HalfSize[3]=Edge;
            EXPECT(!BuildAuthored());
        }
        CoarseSection.HalfSize[3]=.5f;
        CoarseSection.HalfSize[0]*=2;
        EXPECT(!BuildAuthored());
    }
    {
        std::string Error;
        auto Invalid = Surfaces;
        Invalid[0].Albedo.BindlessIndex = KInvalidBindlessIndex;
        EXPECT(CreateCascadeCasters(Device.ResourceAccess(),{*Scene,Invalid,Test::Leaf},Error));
        auto Extrema = Surfaces;
        Extrema[0].UVScaleOffset.X = Extrema[0].UVScaleOffset.Z = std::numeric_limits<float>::max();
        EXPECT(!CreateCascadeCasters(Device.ResourceAccess(),{*Scene,Extrema,Test::Leaf},Error));
        EXPECT(!CreateVirtualCasters(Device.ResourceAccess(),{*Scene,Extrema,Test::Leaf},Error));
        EXPECT(!CreateVirtualCasters(Device.ResourceAccess(),{*Scene,Invalid,Test::Leaf},Error) && !Error.empty());
        auto Damaged = *Scene;
        Damaged.Indices[0] = UINT32_MAX;
        EXPECT(!CreateVirtualCasters(Device.ResourceAccess(),{Damaged,Surfaces,Test::Leaf},Error) && !Error.empty());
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
            Host.ShadowInput.Reset();
            if (!Host.Assets.Renderer.DetachExternalFeature(&Pass)) Host.Assets.Renderer.Shutdown();
        }
    } Guard{Run,Probe};

    {
        // A direct caller can supply a singular inverse without going
        // through the VSM backend's camera inversion. Reject before recording.
        auto& Rdg=*Renderer.GetRDG();
        FRDGBuilder Graph(Rdg);
        const FRenderFrameContext Ctx{Graph.View(),Rdg.Pipelines(),nullptr,&Renderer.GetResolvedCaps()};
        VirtualShadow::FLiveRequest Bad{};
        Bad.Depth=Ctx.Builder.CreateTransientTexture({32,32,1,ERHIFormat::R32_SFloat,
            ERHITextureUsage::Sampled|ERHITextureUsage::ColorAttachment,"Test.InvalidDepthTransform"});
        Bad.ClipToWorld=FVertexObjectData::Identity;
        Bad.ClipToWorld[10]=0;
        VirtualShadow::FLiveResult Result;
        EXPECT(Bad.Depth.IsValid() && !Probe.Maps[0]->Record(Ctx,Bad,Result) && !Result.Counters.IsValid());
        Bad.ClipToWorld=FVertexObjectData::Identity;
        const auto Programs = Test::TestSilhouettes();
        Bad.Geometry.Silhouettes = &Programs; // static provider cannot consume this packet
        EXPECT(!Probe.Maps[0]->Record(Ctx,Bad,Result) && !Result.Counters.IsValid());
        Bad.Geometry.Silhouettes = nullptr;
        Bad.MaterialTime = std::numeric_limits<float>::quiet_NaN();
        EXPECT(!Probe.Maps[0]->Record(Ctx,Bad,Result) && !Result.Counters.IsValid());
        Bad.MaterialTime = 0;
        for (float Invalid : {-1.f,std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::infinity()})
        {
            Bad.Resolution.MaxGeometryErrorTexels=Invalid;
            EXPECT(!Probe.Maps[0]->Record(Ctx,Bad,Result) && !Result.Counters.IsValid());
        }
        Graph.Abort();
    }
    {
        auto& Rdg=*Renderer.GetRDG();
        FRDGBuilder Graph(Rdg);
        const FRenderFrameContext Ctx{Graph.View(),Rdg.Pipelines(),nullptr,&Renderer.GetResolvedCaps()};
        VirtualShadow::FLiveRequest Tiny{};
        Tiny.Depth=Ctx.Builder.CreateTransientTexture({32,32,1,ERHIFormat::R32_SFloat,
            ERHITextureUsage::Sampled|ERHITextureUsage::ColorAttachment,"Test.RescaledProjection"});
        Tiny.ClipToWorld=FVertexObjectData::Identity;
        for (auto& Value:Tiny.ClipToWorld) Value*=1.e-10f;
        VirtualShadow::FLiveResult Result;
        EXPECT(Probe.Maps[0]->Record(Ctx,Tiny,Result) && Result.Counters.IsValid());
        Graph.Abort();
    }
    FLighting Light;
    Light.Camera = {0,0,1.5f};
    Light.SunRadiance.fill(.5f);
    Sh::FLiveVSM Shadows;
    Shadows.Provider = Probe.Maps[0].get();
    Shadows.Casters = Original.get();
    Shadows.Resolution.NearRadius = 16;
    Shadows.Resolution.Levels = 1;
    Shadows.Resolution.Border = 0;
    Shadows.Filter.Rays = 0;
    Shadows.Revision = 1;
    Run.View = {};
    Run.View.Scene = Scene;
    Run.View.Sun = {0,0,1,1};
    Run.View.Lighting = &Light;
    Test::CheckSnapshotShadows(Run, Probe, Surfaces);
    const auto Sample = [&](std::uint32_t Mask = Test::Receiver,float ProjectionScale=1.f)
    {
        Probe.Declared = false;
        const auto Before = Device.GetCounters();
        const auto Submitted = Run.Enqueue(Mask,ProjectionScale,0);
        EXPECT(Renderer.WaitForSubmissions() && Submitted.GetStatus()==ERDGSubmitStatus::Accepted);
        EXPECT(Probe.Declared == bool(Run.ShadowInput.Live));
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
    Run.ShadowInput.Live = &Shadows;
    Light.bRequireShadows = true;
    EXPECT(Sample(0).Counts[1] == 0);
    const auto Cold = Sample();
    const auto Lit = Samples();
    EXPECT(Cold.Counts[1]==4 && Cold.Counts[2]==0 && Cold.Counts[3]==4 && Cold.Published()==4);
    {
        // A single level cannot coarsen. Always keep the four required
        // shadow pages, even when the requested target is zero.
        std::array Grants{FRenderAllocation{.Feature=Run.ShadowStage,.WorkItems=0}};
        Run.Budget.Allocations=Grants;
        const auto Tight=Sample();
        EXPECT(Grants[0].Usage.GraphId && Grants[0].Usage.Bytes && Tight.Counts[18]==0
            && Tight.Counts[19]==4 && Tight.Counts[2]==4 && !Tight.Counts[3] && Samples()==Lit);
        Grants[0].WorkItems=4;
        // Default 85% occupancy limits the four-slot pool to three pages.
        const auto Capped=Sample();
        EXPECT(Capped.Counts[18]==3 && Capped.Counts[19]==1 && Capped.Counts[2]==4);
        const auto SavedLoad=std::exchange(Shadows.Resolution.TargetLoad,1.f);
        const auto WideBudget=Sample();
        Shadows.Resolution.TargetLoad=SavedLoad;
        EXPECT(WideBudget.Counts[18]==4 && WideBudget.Counts[19]==0 && WideBudget.Counts[2]==4);
        Run.Budget={};
    }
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
    {
        const auto Check = [&](const Sh::IVirtualCasters* Source, float Error, unsigned Triangles)
        {
            if (Source!=Shadows.Casters) ++Shadows.Revision;
            Shadows.Casters=Source;
            Shadows.Resolution.MaxGeometryErrorTexels=Error;
            const auto Cut=Sample();
            EXPECT(Cut.Counts[2]==0 && Cut.Counts[3]==4 && Cut.Counts[7]==Triangles);
            EXPECT(Cut.Published()==4 && !Cut.Counts[4] && !Cut.Counts[5]);
            if (Source!=Authored.get() || !Error) EXPECT(Samples()==Lit);
            const auto Cached=Sample();
            EXPECT(Cached.Counts[2]==4 && !Cached.Counts[3] && !Cached.Counts[7]);
        };
        Check(Nano.get(),0,16);
        Check(Nano.get(),1,8);
        Check(Nano.get(),.999f,16);
        Check(Scaled.get(),1,16);
        Check(Scaled.get(),2,8);
        Check(Authored.get(),0,8);
        Check(Authored.get(),1,4);
        Check(Original.get(),.5f,8);
    }
    // An idle page is not published. Revisit it without a redraw, but
    // preserve invalidations even while its receiver is out of view.
    const auto Idle = Sample(0);
    EXPECT(!Idle.Published() && Idle.Counts[13]==4 && !Idle.Counts[14]);
    EXPECT(Sample().Counts[2]==4 && Samples()==Lit);
    const VirtualShadow::FBounds HiddenEdit{{-.28f,.09f,.8f},{-.08f,.31f,.9f}};
    Shadows.Invalidate = {&HiddenEdit,1};
    EXPECT(Sample(0).Counts[13]==3);
    Shadows.Invalidate = {};
    const auto Revisit=Sample();
    EXPECT(Revisit.Counts[2]==3 && Revisit.Counts[3]==1 && Samples()==Lit);
    for (unsigned I=0; I<9; ++I) Sample(0);
    EXPECT(Sample().Counts[3]==4 && Samples()==Lit);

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
    {
        // Move the patch to the adjacent page across the 63/64 word
        // boundary. Also dirty a third page through the explicit list.
        auto Moved=*Scene;
        const auto It=std::ranges::find(Moved.Candidates,Test::Patch,&FCandidate::VisibilityMask);
        EXPECT(It!=Moved.Candidates.end());
        It->Center[1]=Moved.Objects[It->Draw.ObjectIndex].World[13]=-.2f;
        std::string Error;
        auto MovedCasters=CreateVirtualCasters(Device.ResourceAccess(),{Moved,Surfaces,Base | Test::Patch},Error);
        EXPECT(MovedCasters);
        Test::FCountedCasters Data(*MovedCasters);
        const VirtualShadow::FBounds Destination{{-.28f,-.31f,.8f},{-.08f,-.09f,.9f}};
        const VirtualShadow::FBounds Third{{.08f,.09f,.8f},{.28f,.31f,.9f}};
        const std::array Delta{Area,Destination};
        const std::array Explicit{Third,Third};
        Data.Transition={Shadows.Revision,Shadows.Revision+1,Delta};
        ++Shadows.Revision;
        Shadows.Casters=&Data;
        Shadows.Invalidate=Explicit;
        const auto Update=Sample();
        EXPECT(Update.Counts[2]==1 && Update.Counts[3]==3 && Samples()!=Darker);
        const auto Updated=Run.Pixels;
        Shadows.Invalidate={};
        EXPECT(Sample().Counts[2]==4 && Run.Pixels==Updated);
        ++Shadows.Revision;
        Data.Transition={};
        EXPECT(Sample().Counts[3]==4 && Run.Pixels==Updated);
        ++Shadows.Revision;
        Shadows.Casters=Edited.get();
        EXPECT(Sample().Counts[3]==4 && Samples()==Darker);
        Shadows.Invalidate={&Area,1};
    }
    Shadows.Casters = Original.get();
    const auto Removed = Sample();
    EXPECT(Removed.Counts[2]==3 && Removed.Counts[3]==1 && Removed.Counts[0]==1 && Samples()==Lit);
    Shadows.Invalidate = {};
    EXPECT(Sample().Counts[2]==4 && Samples()==Lit);

    {
        // Two pages per receiver pixel along each axis. The map clips
        // the fully covered centre to 64x64 unique requests. Each 8x8
        // group necessarily collides in the 64-entry aggregation table.
        const auto Saved=Shadows.Resolution;
        Shadows.Resolution.NearRadius=.125f;
        const auto Dense=Sample(Test::Receiver,2.f);
        EXPECT(Dense.Counts[8]==4096 && Dense.Counts[1]==4096 && Dense.Counts[4]==4092);

        // Force the highest level while retaining half-metre pages.
        // Exercise both extreme addresses and the other word boundaries.
        const VirtualShadow::FBounds Low{{-.28f,-.31f,.8f},{-.08f,-.09f,.9f}};
        const VirtualShadow::FBounds High{{.08f,.09f,.8f},{.28f,.31f,.9f}};
        const VirtualShadow::FBounds Outside{{99,99,0},{100,100,1}};
        const std::array Diagonal{Low,High,Outside,Low};
        Shadows.Resolution.QualityBias=16;
        Shadows.Resolution.MaxPressureLevels=0;
        struct FCase { unsigned Levels; float Offset; };
        for (auto C : {FCase{1,31.5f},FCase{5,16.f},FCase{13,-16.f},FCase{17,-31.5f}})
        {
            const auto Bit=1u<<(C.Levels-1u);
            Shadows.Resolution.Levels=C.Levels;
            Shadows.Resolution.NearRadius=16.f/float(Bit);
            Light.Camera[0]=Light.Camera[1]=C.Offset;
            const auto First=Sample();
            EXPECT(First.Counts[8]==4 && First.Counts[10]==Bit && First.Counts[3]==4);
            Shadows.Invalidate=Diagonal;
            const auto Partial=Sample();
            EXPECT(Partial.Counts[2]==2 && Partial.Counts[3]==2 && Partial.Counts[10]==Bit);
            Shadows.Invalidate={};
        }
        Shadows.Resolution=Saved;
        Light.Camera[0]=Light.Camera[1]=0;
        EXPECT(Sample().Counts[3]==4 && Samples()==Lit);
    }

    // Spatial culling must preserve the exact masked result on full and
    // partial redraws. Leave the useful casters in the final short group.
    {
        auto Grid=*Scene;
        const auto It=std::ranges::find(Grid.Candidates,Test::Distant,&FCandidate::VisibilityMask);
        EXPECT(It!=Grid.Candidates.end());
        auto C=*It;
        auto O=Grid.Objects[C.Draw.ObjectIndex];
        auto& Batch=Grid.Batches[C.Batch];
        EXPECT(Batch.First+Batch.Count==Grid.Candidates.size());
        constexpr unsigned Extra=262144;
        Grid.Objects.reserve(Grid.Objects.size()+Extra);
        Grid.Candidates.reserve(Grid.Candidates.size()+Extra);
        for (unsigned I=0; I<Extra; ++I)
        {
            C.Center[0]=O.World[12]=-4.f-.1f*float(I%256);
            C.Center[1]=O.World[13]=-4.f-.1f*float(I/256);
            C.Draw.ObjectIndex=static_cast<unsigned>(Grid.Objects.size());
            Grid.Objects.push_back(O);
            Grid.Candidates.push_back(C);
            ++Batch.Count;
        }
        std::string Error;
        const auto Begin=std::chrono::steady_clock::now();
        auto Large=CreateVirtualCasters(Device.ResourceAccess(),{Grid,Surfaces,Base | Test::Patch},Error);
        const double BuildUs=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-Begin).count();
        EXPECT(Large);
        Test::FCountedCasters Data(*Large);
        Shadows.Casters=&Data;
        using EMode=Test::FCountedCasters::EMode;
        Data.Mode=EMode::Invalid;
        const auto Number=Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(Number).Frame==Number);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}));
        EXPECT(Data.Groups==Extra/64+1 && Data.Clusters==Extra+3);
        Data.Mode=EMode::Linear;
        ++Shadows.Revision;
        const auto Linear=Sample();
        const auto Reference=Run.Pixels;
        EXPECT(!Linear.Counts[16] && Linear.Counts[17]==Data.Clusters && Samples()==Darker);
        Data.Mode=EMode::Original;
        ++Shadows.Revision;
        const auto Compact=Sample();
        EXPECT(Compact.Pages==Linear.Pages && Run.Pixels==Reference);
        EXPECT(std::equal(Linear.Counts.begin(),Linear.Counts.begin()+11,Compact.Counts.begin()));
        EXPECT(Compact.Counts[16]>0 && Compact.Counts[16]<=2 && Compact.Counts[17]<=128);
        const auto Cached=Sample();
        EXPECT(!Cached.Counts[16] && !Cached.Counts[17] && Cached.Counts[2]==4 && Run.Pixels==Reference);
        Shadows.Invalidate={&Area,1};
        const auto Local=Sample();
        EXPECT(Local.Counts[2]==3 && Local.Counts[3]==1 && Local.Counts[7]==4);
        EXPECT(Local.Counts[16] && Local.Counts[17]<=128 && Run.Pixels==Reference);

        // Measure only complete GPU timing snapshots from this series. No
        // feedback readback or host wait between the measured submissions.
        Probe.Capture=false;
        for (auto Mode : {EMode::Linear,EMode::Original})
        {
            Data.Mode=Mode;
            constexpr unsigned Frames=32;
            std::array<FRDGExecution,Frames> Results;
            std::array<unsigned,Frames> Intervals{};
            std::array<double,Frames> Cost{};
            unsigned SamplesTaken=0;
            const auto Before=Device.GetCounters();
            for (unsigned I=0; I<Frames; ++I)
            {
                Results[I]=Run.Enqueue(Test::Receiver,1,0);
                Intervals[I]=Renderer.GetLastCompileStats().TimedPassCount;
                const auto& Times=Renderer.GetLastGpuTimings();
                if (Times.empty() || !Times.front().GraphId) continue;
                const auto Id=Times.front().GraphId;
                const auto G=std::ranges::find(Results,Id,&FRDGExecution::GraphId);
                if (G==Results.end()) continue;
                auto& Expected=Intervals[G-Results.begin()];
                if (Expected!=Times.size()) continue;
                Expected=0;
                for (const auto& T:Times)
                {
                    if (T.GraphId!=Id || T.PassName!="VSM.BinCasters") continue;
                    Cost[SamplesTaken++]=T.DurationMs*1000;
                    break;
                }
            }
            EXPECT(Renderer.WaitForSubmissions());
            for (const auto& G:Results) EXPECT(G.GetStatus()==ERDGSubmitStatus::Accepted);
            EXPECT(Device.GetCounters().Readbacks==Before.Readbacks && Device.GetCounters().BlockingUploads==Before.BlockingUploads);
            Run.Read(Results.back().Slot);
            EXPECT(Run.Pixels==Reference);
            std::ranges::sort(std::span(Cost).first(SamplesTaken));
            std::printf("VSM mode=%s clusters=%u groups=%u fine=%u build_us=%.2f samples=%u ",
                Mode==EMode::Original?"grouped":"linear",Data.Clusters,Data.Groups,
                Mode==EMode::Original?Local.Counts[17]:Linear.Counts[17],BuildUs,SamplesTaken);
            if (SamplesTaken) std::printf("gpu_bin_p50_us=%.2f gpu_bin_p95_us=%.2f\n",
                Cost[SamplesTaken/2],Cost[SamplesTaken*95/100]);
            else std::printf("gpu_bin_p50_us=n/a gpu_bin_p95_us=n/a\n");
        }
        Probe.Capture=true;
        Shadows.Casters=Original.get();
        Shadows.Invalidate={};
        ++Shadows.Revision;
        EXPECT(Sample().Counts[3]==4 && Samples()==Lit);
    }

    // A cold, over-budget receiver set must select a complete coarse
    // map before rasterization. Holding this view must not oscillate as
    // the coarser level becomes cheaper. Check the final image as well.
    const auto Baseline=Shadows.Resolution;
    Shadows.Resolution.NearRadius=4;
    Shadows.Resolution.Levels=5;
    Shadows.Resolution.QualityBias=-12;
    Shadows.Resolution.TargetLoad=1;
    const auto CutView=Sample();
    EXPECT(CutView.Counts[8]>16 && CutView.Counts[9]==2 && CutView.Counts[1]==4);
    EXPECT(CutView.Counts[10]==4 && !CutView.Counts[4] && !CutView.Counts[5] && Samples()==Lit);
    for (unsigned I=0; I<24; ++I)
    {
        const auto Still=Sample();
        EXPECT(Still.Counts[9]==2 && Still.Counts[2]==4 && !Still.Counts[3] && Samples()==Lit);
    }
    for (unsigned I=1; I<=20; ++I)
    {
        const auto Room=Sample(0);
        EXPECT(Room.Counts[9]==2-I/10 && !Room.Counts[8] && !Room.Counts[4]);
    }
    // A declared cut must not inherit a previous view's pressure. Even on
    // the first graph, an overloaded new view must still respect the budget.
    Shadows.CameraCut=true;
    EXPECT(Sample().Counts[9]==2);
    Shadows.Resolution.NearRadius=16;
    Shadows.CameraCut=false;
    // Exact fit must eventually restore full resolution. All three
    // levels here demand four pages, the entire effective allowance.
    for (unsigned I=1; I<=20; ++I)
    {
        const auto Continuous=Sample();
        EXPECT(Continuous.Counts[9]==2-I/10 && !Continuous.Counts[12] && Continuous.Counts[15]==I%10);
        EXPECT(Continuous.Counts[8]==4 && Continuous.Counts[18]==4 && !Continuous.Counts[19]);
    }
    Shadows.Resolution.NearRadius=4;
    EXPECT(Sample().Counts[9]==2);
    Shadows.Resolution.NearRadius=16;
    Shadows.CameraCut=true;
    const auto Fresh=Sample();
    EXPECT(Fresh.Counts[1]==4 && !Fresh.Counts[9] && !Fresh.Counts[11] && !Fresh.Counts[15] && Samples()==Lit);
    EXPECT(Sample().Counts[2]==4 && Samples()==Lit);
    Shadows.CameraCut=false;
    EXPECT(!Sample().Counts[9]);
    Shadows.Resolution.NearRadius=4;
    Shadows.Resolution.MaxPressureLevels=0;
    const auto Fixed=Sample();
    EXPECT(!Fixed.Counts[9] && Fixed.Counts[4]==Fixed.Counts[8]-4 && Fixed.Counts[4]>0);
    Shadows.Resolution=Baseline;
    // A perspective matrix looking down -Z with a slightly rotated
    // camera. The homogeneous row of its inverse can contain roundoff.
    const auto Identity=Run.View.ViewProjection;
    Run.View.ViewProjection={1,.012f,-.000001f,.01f, -.012f,1,.000002f,-.02f,
        .01f,-.02f,.0001f,-1.f, -.015f,.03f,.11985f,1.5f};
    Shadows.Resolution.Levels=17;
    Shadows.Resolution.TargetLoad=1;
    Shadows.Resolution.NearRadius=1.28f;
    const auto Wide=Sample();
    EXPECT(Wide.Counts[8] && !Wide.Counts[4] && !Wide.Counts[5] && Wide.Counts[10]>1);
    const auto Zoom=Sample(Test::Receiver,2.f);
    EXPECT(Zoom.Counts[8] && !Zoom.Counts[4] && !Zoom.Counts[5]);
    EXPECT(Zoom.Counts[10]*2u==Wide.Counts[10]);
    Run.View.ViewProjection=Identity;
    Shadows.Resolution=Baseline;
    EXPECT(Sample().Counts[1]==4 && Samples()==Lit);

    // A caster behind every receiver is skipped. Looking through to a
    // deeper receiver must expand that very same cached tile's coverage.
    // The update also exercises the mask with an empty indirect list.
    Run.View.ViewProjection[10]=1.f/16;
    Run.View.ViewProjection[14]=.8f;
    Shadows.Casters=Behind.get();
    ++Shadows.Revision;
    const auto FrontOnly=Sample();
    EXPECT(FrontOnly.Counts[1]==4 && !FrontOnly.Counts[0] && Samples()==Bright);
    const auto BehindView=Sample(Test::DeepReceiver);
    EXPECT(BehindView.Counts[1]==4 && !BehindView.Counts[2] && BehindView.Counts[0]==4);
    EXPECT((Samples()==std::array<unsigned,4>{}));
    EXPECT(Sample(Test::DeepReceiver).Counts[2]==4);
    EXPECT(Sample().Counts[2]==4 && Samples()==Bright);
    Run.View.ViewProjection=Identity;
    ++Shadows.Revision;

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
    // Bindless is active for this pipeline, but this shadow policy cannot
    // silently select the textured path. Reuse the same map after rejection.
    Run.ShadowInput.Mode = FTestShadowInput::EMode::Untextured;
    Shadows.Casters = Original.get();
    ++Shadows.Revision;
    Reject(Test::FProbe::EReject::None,false);
    Shadows.Casters = Opaque.get();
    ++Shadows.Revision;
    const auto Plain = Sample();
    EXPECT(Plain.Published()==4 && Plain.Counts[3]==4 && Plain.Counts[0]==4);
    EXPECT((Samples()==std::array<unsigned,4>{}));
    Run.ShadowInput.Mode = FTestShadowInput::EMode::Full;
    const FVirtualShadows Prebuilt{};
    Run.ShadowInput.Prebuilt = &Prebuilt;
    Reject(Test::FProbe::EReject::None,false); // cannot bind live and prebuilt data at once
    Run.ShadowInput.Prebuilt = nullptr;
    Shadows.Casters = nullptr;
    Reject(Test::FProbe::EReject::None,false);
    Shadows.Casters = Opaque.get();
    Shadows.Filter.DepthBias = -1.f;
    Reject(Test::FProbe::EReject::None,false);
    Shadows.Filter.DepthBias = 1.f/65536.f;
    Shadows.Resolution.Border = 2;
    Reject(Test::FProbe::EReject::None,false);
    Shadows.Resolution.Border = 0;
    Shadows.Resolution.TargetLoad = 0;
    Reject(Test::FProbe::EReject::None,false);
    Shadows.Resolution=Baseline;
    Shadows.Resolution.MaxPressureLevels = 5;
    Reject(Test::FProbe::EReject::None,false);
    Shadows.Resolution=Baseline;
    Shadows.Resolution.QualityBias = std::numeric_limits<float>::quiet_NaN();
    Reject(Test::FProbe::EReject::None,false);
    Shadows.Resolution=Baseline;
    // Abandon a different caster revision after the atlas is declared.
    // Returning to the accepted one must still hit every page.
    for (auto Stage : {Test::FProbe::EReject::Abort,Test::FProbe::EReject::Admission})
    {
        Shadows.Invalidate={&Area,1};
        Reject(Stage,true);
        Shadows.Invalidate={};
        EXPECT(Sample().Counts[2]==4);
        ++Shadows.Revision;
        Reject(Stage,true);
        --Shadows.Revision;
        const auto Stable=Sample();
        EXPECT(Stable.Counts[2]==4 && !Stable.Counts[3] && Stable.Published()==4);
        EXPECT((Samples()==std::array<unsigned,4>{}));
    }
    ++Shadows.Revision;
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

    {
        Test::FCountedCasters Shared(*Original);
        Test::FSharedViews Pair;
        FShadowPipeline::TProducer<Test::FProjectVSMTraits> ProjectStage;
        std::array Grants{FRenderAllocation{.Feature=&ProjectStage,.WorkItems=3}};
        Pair.Primary=Shadows;
        Pair.Primary.Casters=&Shared;
        Pair.Primary.Revision=0;
        Pair.Secondary=Pair.Primary;
        EXPECT(Renderer.AttachExternalFeature(&Pair));
        struct FPairGuard
        {
            FRenderer& Owner;
            Test::FSharedViews& Producer;
            FTestShadowInput& Inputs;
            Sh::FLiveVSM* Saved;
            FRenderBudgetPlan& Budget;
            IRenderFeature* Stage = nullptr;
            ~FPairGuard()
            {
                Inputs.Live=Saved;
                Budget={};
                if ((Stage && !Owner.DetachExternalFeature(Stage))
                    || !Owner.DetachExternalFeature(&Producer)) Owner.Shutdown();
            }
        } PairGuard{Renderer,Pair,Run.ShadowInput,std::exchange(Run.ShadowInput.Live,nullptr),Run.Budget};
        EXPECT(Renderer.AttachExternalFeature(&ProjectStage));
        PairGuard.Stage=&ProjectStage;
        // Sharing the page writer is invalid. The aborted graph must not
        // poison either the next caster import or the main cache reservation.
        Reject(Test::FProbe::EReject::None,false);
        Pair.Secondary.Provider=Probe.Maps[1].get();
        Run.Budget.Allocations=Grants;
        for (unsigned I=0; I<2; ++I)
        {
            // Odd grants give the main view the extra page, even if
            // that leaves the capture with a zero soft target.
            Grants[0].WorkItems=I ? 1u : 3u;
            const auto Before=Shared.Imports;
            Probe.Declared=false;
            const auto Graph=Run.Enqueue(Test::Receiver,1,0);
            EXPECT(Probe.Declared && Shared.Imports==Before+1);
            EXPECT(Renderer.WaitForSubmissions() && Graph.GetStatus()==ERDGSubmitStatus::Accepted);
            Run.Read(Graph.Slot);
            Test::FSnapshot Main;
            std::array<std::uint32_t,20> Capture{};
            EXPECT(Device.ReadbackBuffer(Probe.Readback,std::as_writable_bytes(std::span(&Main,1))));
            EXPECT(Device.ReadbackBuffer(Probe.Readback,std::as_writable_bytes(std::span(Capture)),sizeof(Main)));
            // The same four requests fit the main 2x2 pool, while the
            // independent one-page capture must report three misses.
            EXPECT(Main.Counts[1]==4 && !Main.Counts[4] && Main.Published()==4 && Samples()==Lit);
            EXPECT(Capture[1]==4 && Capture[4]==3 && Capture[3]==1);
            EXPECT(Main.Counts[18]==2-I && Main.Counts[19]==2+I);
            EXPECT(Capture[18]==1-I && Capture[19]==3+I);
            EXPECT(Grants[0].Usage.Bytes && Main.Counts[18]+Capture[18]==Grants[0].WorkItems);
        }
    }

    // Drive multiple in-flight graphs without counter copies, host reads
    // or waits between submissions. Verify the retired image only once.
    Shadows.Revision = 0;
    Shadows.Casters = Original.get();
    Probe.Capture = false;
    const auto Submit = [&] { return Run.Enqueue(Test::Receiver,1,0); };
    constexpr unsigned Warmup=72, Frames=96;
    for (unsigned I=0; I<Warmup; ++I) Submit();
    EXPECT(Renderer.WaitForSubmissions());
    FRHIResourceInspectStats Before{},After{};
    Device.GetResourceInspectStats(Before);
    const auto Initial = Renderer.GetRDG()->GetTransientStats();
    const auto Counters = Device.GetCounters();
    std::array<FRDGExecution,Frames> Graphs;
    std::array<std::uint32_t,Frames> PendingIntervals{};
    std::array<double,Frames> VsmUs{}, RasterUs{};
    unsigned SampleCount=0;
    const auto Start = std::chrono::steady_clock::now();
    for (unsigned Frame=0; Frame<Frames; ++Frame)
    {
        Graphs[Frame] = Submit();
        PendingIntervals[Frame]=Renderer.GetLastCompileStats().TimedPassCount;
        // Timestamps arrive asynchronously. Count only complete snapshots
        // from this measured batch, once per source graph. Several distinct
        // reset passes share a name and contribute separately to the sum.
        const auto& Timings=Renderer.GetLastGpuTimings();
        if (Timings.empty() || !Timings.front().GraphId) continue;
        const auto Id=Timings.front().GraphId;
        const auto It=std::ranges::find(Graphs,Id,&FRDGExecution::GraphId);
        if (It==Graphs.end()) continue;
        const auto Index=static_cast<std::size_t>(It-Graphs.begin());
        if (Timings.size()!=PendingIntervals[Index]) continue;
        bool Marked=false, Rasterized=false;
        double Total=0, Raster=0;
        for (const auto& T : Timings)
        {
            if (T.GraphId!=Id || !T.PassName.starts_with("VSM.")) continue;
            Total+=T.DurationMs;
            if (T.PassName=="VSM.MarkDepth") Marked=true;
            if (T.PassName=="VSM.PhysicalPageRaster") { Rasterized=true; Raster+=T.DurationMs; }
        }
        if (!Marked || !Rasterized) continue;
        PendingIntervals[Index]=0;
        VsmUs[SampleCount]=Total*1000;
        RasterUs[SampleCount]=Raster*1000;
        ++SampleCount;
    }
    EXPECT(Renderer.WaitForSubmissions());
    const auto Us = std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-Start).count()/Frames;
    Device.GetResourceInspectStats(After);
    Run.CheckSteady("live-vsm",Before,After,Initial,Renderer.GetRDG()->GetTransientStats(),Counters,Graphs);
    Run.Read(Graphs.back().Slot);
    EXPECT(Samples()==Lit && !Device.GetCounters().ValidationErrors && !Device.GetCounters().ValidationWarnings);
    std::printf("GPUDriven live VSM requested=%u hits=%u partial_redraw=%u misses=%u graphs=%u cpu_submit_avg_us=%.2f "
                "gpu_samples=%u ",Cold.Counts[1],Hit.Counts[2],Patch.Counts[3],Small.Counts[4],Frames,Us,SampleCount);
    if (!SampleCount)
        std::printf("gpu_vsm_sum_p50_us=n/a gpu_vsm_sum_p95_us=n/a gpu_raster_p50_us=n/a gpu_raster_p95_us=n/a\n");
    else
    {
        std::ranges::sort(std::span(VsmUs).first(SampleCount));
        std::ranges::sort(std::span(RasterUs).first(SampleCount));
        const auto P50=SampleCount/2, P95=SampleCount*95/100;
        std::printf("gpu_vsm_sum_p50_us=%.2f gpu_vsm_sum_p95_us=%.2f gpu_raster_p50_us=%.2f gpu_raster_p95_us=%.2f\n",
                    VsmUs[P50],VsmUs[P95],RasterUs[P50],RasterUs[P95]);
    }
}
