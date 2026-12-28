// Copyright (c) 2026 Maho Engine contributors.
// Included in GPUDrivenTests.cpp after the independent GPU test fixtures.
#pragma once

namespace DesktopMatrix
{
// Cook the receiver itself. The shadow caster and glass stay ordinary rigid
// geometry, so both kinds of candidate share one BVH, one view and one HZB.
FVirtualGeometry CookReceiver(const FScene& Scene)
{
    std::vector<FVec3> Positions, Normals;
    std::vector<FVec2> UV;
    std::vector<std::uint32_t> Indices;
    constexpr std::uint32_t Cells = 16, Pitch = Cells + 1;
    for (std::uint32_t Y = 0; Y < Pitch; ++Y)
        for (std::uint32_t X = 0; X < Pitch; ++X)
        {
            const float U = static_cast<float>(X)/Cells, V = static_cast<float>(Y)/Cells;
            Positions.emplace_back((U-.5f)*.72f, (V-.5f)*.8f, .0002f*((X+Y)&1u));
            Normals.emplace_back(0.f, 0.f, 1.f);
            UV.emplace_back(U, V);
            if (X == Cells || Y == Cells) continue;
            const auto A = X + Y*Pitch;
            Indices.insert(Indices.end(), {A, A+1, A+Pitch, A+Pitch, A+1, A+Pitch+1});
        }
    const FNanoMeshBuildInput Input{Positions, Normals, UV, Indices, "Matrix.Receiver", {}};
    FNanoMeshBuildOptions Options{};
    Options.MaxClusterTriangles = 8;
    Options.MinClustersPerGroup = 4;
    Options.MaxClustersPerGroup = 8;
    Options.MaxClustersPerPage = 3;
    Options.bAllowGroupsToSpanPages = true;
    Options.MaxLodLevels = 2;
    const auto Cook = CreateNanoMeshBuilder();
    FNanoMeshAsset Built;
    EXPECT(Cook && Cook->BuildClusterHierarchy(Input, Options, Built));
    EXPECT(Built.LodCount == 2 && Built.Pages.size() > Built.RootPageCount);
    std::uint32_t Anchor = KVirtualRoot;
    for (std::uint32_t I = 0; I < Scene.Candidates.size(); ++I)
        if (Scene.Candidates[I].VisibilityMask == LiveShadowTest::Receiver) Anchor = I;
    const FNanoSection Binding{Anchor, &Built, 0.f, false};
    FScene Expanded;
    FVirtualTree Tree;
    std::string Error;
    EXPECT(BuildNanoMeshTree(Scene, {&Binding,1}, Expanded, Tree, Error));
    std::vector<std::uint32_t> Pages;
    for (std::uint32_t I = 0; I < Tree.Parents.size(); ++I) Pages.push_back(I);
    FVirtualGeometry Result;
    EXPECT(PrepareVirtualGeometry(Expanded, Tree, Pages, 1, Result, Error));
    Result.Eye = {0,0,1.5f};
    return Result;
}

void PrepareCards(FCardProducer& Cards)
{
    const std::array Quad{FVec3{-.8f,-.8f,.5f}, FVec3{.8f,-.8f,.5f},
                          FVec3{.8f,.8f,.5f}, FVec3{-.8f,.8f,.5f}};
    const std::array Triangles{0u,1u,2u,0u,2u,3u};
    SC::FMesh M{42,Quad,{},Triangles,{.5f,.5f,.5f},{.25f,.25f,.25f},1,64};
    std::string Error;
    EXPECT(Cards.Cache && Cards.Cache->Build({&M,1},128,Cards.Capture,Error));
    SC::FSkyDome Sky;
    Sky.SunDiskIntensity = 0;
    EXPECT(Cards.Cache->BakeSky(Sky,16,Cards.Sky));
    Cards.Request.Capture = std::make_shared<const SC::FCapture>(Cards.Capture);
    Cards.Request.Sky = std::make_shared<const SC::FSky>(Cards.Sky);
    Cards.Request.SkyScale = 0;
}

// The blue UI triangle overlaps half of the magenta scene sprite. This
// fixture only supplies inputs. All drawing belongs to AssemblePipeline.
struct FInputTraits
{
    using FProduces = std::tuple<Maho::Sprite::FSceneOverlayRequest, FUIDrawSnapshot>;
    static constexpr std::string_view Name = "Test.MatrixInputs";
    static constexpr int Order = -1;
    static constexpr bool Required = true;
    static constexpr auto Requirements = Sh::FVSMTraits::Requirements;
};
struct FInputs final : TRenderFeatureBase<FInputTraits>
{
    std::shared_ptr<const FScene> Scene;
    std::vector<FSurface> MaterialsForShadow;
    std::unique_ptr<VirtualShadow::ILiveShadowMap> Map;
    std::unique_ptr<Sh::IVirtualCasters> Casters;
    Sh::FLiveVSM Shadows;
    std::array<FRHITextureHandle,2> Pyramids{};
    FOcclusion History;
    FUIDrawSnapshot Overlay;
    std::array<Maho::Sprite::FSprite, 1> Markers{};
    bool OnAttach(const FRenderContext& Ctx) override
    {
        try
        {
            auto Atlas = std::make_shared<FUIDrawAtlas>();
            Atlas->Revision = 1;
            Atlas->Width = Atlas->Height = 1;
            Atlas->RGBA = {std::byte{},std::byte{},std::byte{255},std::byte{255}};
            auto Packet = std::make_shared<FUIDrawPacket>();
            Packet->Revision = 1;
            Packet->Width = Packet->Height = Side;
            Packet->Vertices = {{0,0,.5f,.5f,0xFFFFFFFFu}, {16,0,.5f,.5f,0xFFFFFFFFu},
                                {0,16,.5f,.5f,0xFFFFFFFFu}};
            Packet->Indices = {0,1,2};
            Packet->Commands.push_back({0,3,0,0,16,16});
            Packet->Atlases.push_back(std::move(Atlas));
            Overlay = std::move(Packet);
            std::string Error;
            Map = VirtualShadow::CreateLive(Ctx,{2,16},Error);
            Casters = CreateVirtualCasters(*Ctx.RHI,{*Scene,MaterialsForShadow,LiveShadowTest::Patch},Error);
            for (auto& Texture : Pyramids) Texture = Ctx.RHI->CreateTexture(FOcclusion::Describe({Side,Side}));
            if (!Map || !Casters || !Pyramids[0].IsValid() || !Pyramids[1].IsValid())
            {
                OnDetach(Ctx);
                return false;
            }
            Shadows.Provider = Map.get();
            Shadows.Casters = Casters.get();
            Shadows.Resolution.NearRadius = 16;
            Shadows.Resolution.Levels = 1;
            Shadows.Resolution.Border = 0;
            Shadows.Filter.Rays = 0;
            Shadows.Revision = 1;
            return true;
        }
        catch (...) { OnDetach(Ctx); throw; }
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        Shadows = {};
        History.Reset();
        if (Map) Map->Shutdown();
        Map.reset();
        Casters.reset();
        for (auto T : Pyramids) if (T.IsValid()) Ctx.RHI->DestroyTexture(T);
        Pyramids = {};
    }
    void OnDeviceFault() noexcept override
    {
        Shadows = {};
        History.Reset();
        if (Map) Map->OnDeviceFault();
        if (Casters) Casters->OnDeviceFault();
        Map.reset();
        Casters.reset();
        Pyramids = {};
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        using FRequest = Maho::Sprite::FSceneOverlayRequest;
        if (!History.Prepare(Pyramids, Ctx.TargetExtent, 0)) return Ctx.RequestAbort();
        Ctx.Blackboard->Emplace<FRequest>(FRequest{Markers});
        Ctx.Blackboard->Emplace<FUIDrawSnapshot>(Overlay);
    }
};
} // namespace DesktopMatrix

void TestGPUDrivenPipeline(const FWorkerPool& Pool, FTaskSystem& Tasks, IRHI& Device)
{
    namespace Tr = Maho::Translucency;
    namespace Test = LiveShadowTest;
    using FMatrixGeometry = TGeometryRenderFeature<TGeometryTraits<Tr::FWeightedOITTraits>>;
    using FMatrixLights = TLightCullingTraits<false,true>;
    using FDeferred = TDeferredLightingTraits<FMatrixLights,FVirtualOnly,FGI>;
    static_assert(!FMatrixLights::bClustered && FMatrixLights::bMega && FGI::Cards);
    static_assert(FDeferred::ResolveVariantCount == 12);
    DesktopMatrix::FInputs Inputs;
    Inputs.Scene = Test::MakeScene();
    Inputs.MaterialsForShadow = {{Left,{1,1,1,1}}, {Right,{0,1,0,1}}, {Override,{1,0,0,1}},
                                 {Coarse,{1,0,0,.5f}}, {Ground,{1,1,1,1}}};
    Inputs.MaterialsForShadow[3].Blend = ESurfaceBlend::Translucent;
    Inputs.MaterialsForShadow[3].Model = ESurfaceModel::Unlit;
    auto Virtual = DesktopMatrix::CookReceiver(*Inputs.Scene);
    FCardProducer Cards;
    DesktopMatrix::PrepareCards(Cards);
    FTestShadowInput ShadowInput;
    ShadowInput.Live = &Inputs.Shadows;
    FMatrixGeometry Geometry(Inputs.MaterialsForShadow);
    FSelectionFeature Selection;
    TMaterialResolveRenderFeature<FMatrixGeometry, FSelectionFeature> Raster;
    static_assert(std::is_same_v<decltype(Raster), FRasterFeature>);
    FHZBFeature HZBPass;
    FRetestFeature Retest;
    FVirtualOnly::TProducer<Sh::FVSMTraits> VSM;
    TGIRenderFeature<FGI> GI;
    TLightCullingRenderFeature<FMatrixLights> Lights;
    TLightingRenderFeature<FDeferred> Lighting;
    Tr::TRenderFeature<Tr::FWeightedOITTraits> OIT;
    Maho::Sprite::TSpriteRenderFeature<Maho::Sprite::FSceneOverlayTraits> Sprites;
    FPostProcessConfig Transform;
    Transform.ToneMapping = EToneMapping::Clamp;
    TPostProcessRenderFeature<FDesktopPostProcessTraits> Post(Transform);
    TUIRenderFeature<FUIRenderTraits> UI;
    TOutputRenderFeature<FOutputTraits> Output;
    FRenderer Renderer;
    // Intentionally reverse registration. Execution order follows the traits.
    EXPECT(Renderer.AssemblePipeline(Output, UI, Post, Sprites, OIT, Lighting, Lights, GI, VSM,
                                     Retest, HZBPass, Raster, Selection, Geometry, Inputs, ShadowInput, Cards));
    FRenderFrameworkDesc Desc;
    Desc.DebugName = "GPUDriven.Matrix";
    Desc.InitialExtent = {Side,Side};
    Desc.FramesInFlight = 2;
    EXPECT(Renderer.Initialize(Pool,std::move(Desc)));
    EXPECT(!Renderer.DetachExternalFeature(&Geometry));
    auto& Batch = Sprites.GetBackend();
    constexpr FPixel SolidWhite{255,255,255,255}, MarkerColor{255,0,255,255};
    EXPECT(Batch.AddAtlas({1,1},std::as_bytes(std::span(SolidWhite))) == 0u);
    auto& Marker = Inputs.Markers.front();
    Marker.Material = Batch.CreateInstance({1,0,1,1});
    Marker.Rect = {0,0,16,16};
    EXPECT(Marker.Material.IsValid());
    auto& Material = *Renderer.GetMaterial();
    WaitForPrograms(Geometry,Material);
    const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!Material.IsPermutationReady(Marker.Material, Maho::Sprite::FactoryName, Maho::Sprite::PassName))
    {
        EXPECT(std::chrono::steady_clock::now() < Deadline);
        Material.PumpAsyncCompilations();
        std::this_thread::yield();
    }

    FAssets Assets{Device,Renderer};
    FRun Run{Assets,Tasks,ShadowInput,{},{}};
    FSurfaceCache Cache;
    Cache.Provider = &Cards.Output.Binding;
    FLocalLight Point;
    Point.Position = {.18f,0,1.5f};
    Point.Radius = 3;
    Point.Radiance.fill(.2f);
    FLighting Light;
    Light.SurfaceCache = &Cache;
    Light.SkyScale = 0;
    Light.Camera = Virtual.Eye;
    Light.SunRadiance.fill(.4f);
    Light.bRequireShadows = true;
    Light.Path = ELightPath::MegaLights;
    Light.Lights = {&Point,1};
    FVisibility Visibility;
    Visibility.Camera = Virtual.Eye;
    const auto Spatial = GetService<ISpatialAccelService>();
    EXPECT(Spatial);
    Run.View.Scene = Virtual.Scene;
    Run.View.VirtualGeometry = &Virtual;
    Run.View.Hierarchy = BuildHierarchy(Virtual.Scene,*Spatial);
    EXPECT(Run.View.Hierarchy);
    Run.View.Visibility = &Visibility;
    Run.View.Occlusion = &Inputs.History;
    Run.View.Sun = {0,0,1,1};
    Run.View.Lighting = &Light;
    constexpr unsigned AllLayers = Test::Receiver | Test::Glass;
    std::array<bool,2> AtlasResident{};
    const auto Submit = [&]()
    {
        const bool Reproject = Inputs.History.GetCommittedGraphId() != 0;
        const auto Execution = Run.Enqueue(AllLayers,1,0);
        EXPECT(Renderer.WaitForSubmissions());
        EXPECT(Execution.GetStatus() == ERDGSubmitStatus::Accepted);
        EXPECT(Inputs.History.GetCommittedGraphId() == Execution.GraphId);
        const auto& Board = Renderer.GetBlackboard();
        const auto* Scene = Board.Find<GPUDriven::FOutput>();
        const auto* Shadows = Board.Find<Sh::FVSMFeedback>();
        const auto* Blend = Board.Find<Tr::FOutput>();
        const auto* Views = Board.Find<FRenderViews>();
        const auto* Retested = Board.Find<FRetestedViews>();
        EXPECT(!Board.Find<FView>() && !Board.Find<Tr::FRequest>());
        EXPECT(!Board.Contains<Maho::Sprite::FSceneOverlayRequest>());
        EXPECT(Batch.GetStats().Visible == 1 && Batch.GetStats().Draws == 1);
        EXPECT(Scene && Scene->HierarchyMask.IsValid() && Scene->VirtualGeometry.Mask.IsValid());
        EXPECT(Scene->Pyramid.IsValid() && Scene->Visibility.Ids.IsValid());
        EXPECT(Inputs.History.GetCommittedGraphId() == Execution.GraphId);
        EXPECT(!Board.Contains<HZB::FRequests>());
        EXPECT(Retested && Retested->Count == (Reproject ? 1u : 0u));
        EXPECT(Scene->Lighting.Reservoirs.IsValid() && !Scene->Lighting.LightGrid.IsValid());
        EXPECT(Shadows && Shadows->Main.Counters.IsValid() && Shadows->Main.PageTable.IsValid());
        EXPECT(Blend && !Blend->Sorted && Blend->Composites == 1 && Scene->TranslucentCount.IsValid());
        EXPECT(Views && Views->Main.SceneDepth.Texture.IsValid() && Views->Main.SceneColor.Texture.IsValid());
        EXPECT(Views->Main.DisplayColor.Texture.IsValid() && Views->Main.OutputColor.Texture.IsValid());
        EXPECT(UI.GetLastFrameStats().DrawCalls == 1);
        EXPECT(Execution.Slot < AtlasResident.size());
        EXPECT(UI.GetLastFrameStats().AtlasUploads == (AtlasResident[Execution.Slot] ? 0u : 1u));
        AtlasResident[Execution.Slot] = true;
        if (Cards.Output.Update == SC::EUpdate::ReadOnly) EXPECT(!Cards.Output.TextureUploadBytes);
        return Execution;
    };
    const auto PixelAt = [&](unsigned X, unsigned Y)
    {
        FPixel Pixel{};
        std::memcpy(Pixel.data(),Run.Pixels.data()+sizeof(FPixel)*(X+Side*Y),sizeof(FPixel));
        return Pixel;
    };
    Run.Read(Submit().Slot);
    const auto InitialColor = PixelAt(76,64);
    EXPECT(PixelAt(2,2) == Blue && InitialColor[0] >= 127 && InitialColor[0] <= 130 && InitialColor[1] > 0);
    EXPECT(PixelAt(13,13) == MarkerColor);
    // The off-camera caster covers just one of two mirrored green samples.
    // The 50% red glass is in front of both pixels.
    const auto Upper = PixelAt(52,52), Lower = PixelAt(52,76);
    EXPECT(std::abs(int(Upper[1])-int(Lower[1])) >= 4);
    EXPECT(std::abs(int(Upper[0])-int(Lower[0])) <= 2);
    EXPECT(Cards.Output.TextureUploadBytes);
    // Move the opaque marker over the glass. OIT must precede sprites, while
    // the UI remains on top at its original screen position.
    Marker.Rect = {68,56,16,16};
    Run.Read(Submit().Slot);
    EXPECT(PixelAt(76,64) == MarkerColor && PixelAt(13,13) != MarkerColor && PixelAt(2,2) == Blue);
    Marker.Rect = {0,0,16,16};
    // A clustered request cannot silently take the MegaLights path. Rejected
    // graphs must not rotate the history or publish page cache changes.
    Light.Path = ELightPath::Clustered;
    const auto BeforeAbort = Inputs.History.GetCommittedGraphId();
    const auto Number = Tasks.Frame()+1;
    EXPECT(Tasks.Advance(Number).Frame == Number);
    EXPECT(!Renderer.RenderFrame(Tasks,{.UserFrameData=&Run.View}));
    EXPECT(Inputs.History.Poll() == ERDGSubmitStatus::Invalid && Inputs.History.GetCommittedGraphId() == BeforeAbort);
    EXPECT(!Renderer.GetBlackboard().Find<GPUDriven::FOutput>() && !Renderer.GetBlackboard().Find<FView>());
    Light.Path = ELightPath::MegaLights;
    Run.Read(Submit().Slot);
    EXPECT(Cards.Output.Update == SC::EUpdate::ReadOnly && !Cards.Output.TextureUploadBytes);
    EXPECT(PixelAt(76,64) == InitialColor && PixelAt(13,13) == MarkerColor && PixelAt(2,2) == Blue);
    Cache.Scale = 0;
    Run.Read(Submit().Slot);
    EXPECT(PixelAt(76,64)[1] < InitialColor[1]);
    const auto Direct = PixelAt(76,64);
    Point.Radiance.fill(.001f);
    Run.Read(Submit().Slot);
    EXPECT(PixelAt(76,64)[1] < Direct[1]);
    Point.Radiance.fill(.2f);
    Cache.Scale = 1;

    constexpr unsigned Warmup = 72, Frames = 24;
    for (unsigned I = 0; I < Warmup; ++I) Submit();
    FRHIResourceInspectStats Before{}, After{};
    Device.GetResourceInspectStats(Before);
    const auto Counters = Device.GetCounters();
    const auto Initial = Renderer.GetRDG()->GetTransientStats();
    std::array<FRDGExecution,Frames> Submitted;
    std::array<double,Frames> DriverUs{};
    std::uint64_t LastTimed = 0;
    unsigned Timed = 0;
    double PassMs = 0;
    using Clock = std::chrono::steady_clock;
    for (unsigned I = 0; I < Frames; ++I)
    {
        const auto Start = Clock::now();
        Submitted[I] = Submit();
        DriverUs[I] = std::chrono::duration<double,std::micro>(Clock::now()-Start).count();
        const auto& Uploads = Renderer.GetBlackboard().Find<GPUDriven::FOutput>()->Uploads;
        EXPECT(!Uploads.ResidentUploadBytes && !Uploads.ResidentBuffersCreated);
        // Timestamps can lag, repeat or be unavailable. Pass sums only cover
        // measured graphics queue intervals, not wall time or async compute.
        const auto& Samples = Renderer.GetLastGpuTimings();
        if (!Samples.empty() && Samples.front().GraphId >= Submitted.front().GraphId
            && Samples.front().GraphId > LastTimed)
        {
            LastTimed = Samples.front().GraphId;
            ++Timed;
            for (const auto& Sample : Samples) if (Sample.GraphId == LastTimed) PassMs += Sample.DurationMs;
        }
    }
    std::ranges::sort(DriverUs);
    Device.GetResourceInspectStats(After);
    Run.CheckSteady("PC-GPUDriven",Before,After,Initial,Renderer.GetRDG()->GetTransientStats(),Counters,Submitted);
    Run.Read(Submitted.back().Slot);
    EXPECT(PixelAt(76,64) == InitialColor && PixelAt(13,13) == MarkerColor && PixelAt(2,2) == Blue);
    EXPECT(!Device.GetCounters().ValidationErrors && !Device.GetCounters().ValidationWarnings);
    std::printf("PC GPUDriven matrix %ux%u BVH/NanoMesh/HZB/VSM/MegaLights/SurfaceCache/Deferred/OIT/Sprite/Desktop/UI/Output "
                "warmup=%u frames=%u passes=%u driver_submit_p50_us=%.2f driver_submit_p95_us=%.2f "
                "gpu_graph_samples=%u measured_pass_sum_avg_us=%.2f\n", Side,Side,Warmup,Frames,
                Renderer.GetLastCompileStats().ExecutedPassCount, DriverUs[Frames/2], DriverUs[Frames*95/100],
                Timed, Timed ? PassMs * 1000 / Timed : 0.);
    Renderer.Shutdown();
    EXPECT(Batch.WasCleanupSuccessful() && Geometry.WasReleased() && !Device.IsInitialized());
}
