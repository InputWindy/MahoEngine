// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// These producers have no explicit dependencies or NeverCull flags. Only
// material reads keep them alive. Every new graph replaces all four resources.
struct FMaterialSnapshots final : IRenderFeature
{
    enum class ECase { Normal, Swap, Missing, Dimension, Depth, Kind, Stale, NoBindings, NoFirst };
    ECase Test{};
    FRDGTextureHandle Previous{};
    FMaterialPassBindingLayout Feedback;
    bool Entered{};

    std::string_view GetName() const noexcept override { return "Test.MaterialSnapshots"; }
    std::int32_t GetOrder() const noexcept override { return -50; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto* View = Ctx.Blackboard->Find<FView>();
        if (!View) return Ctx.RequestAbort();
        if (Test==ECase::NoBindings) { Entered = true; return; }
        auto& Graph = Ctx.Builder;
        using T = ERHITextureUsage;
        using B = ERHIBufferUsage;
        using M = ERHIMemoryUsage;
        constexpr auto ColorUsage = T::ColorAttachment | T::Sampled;
        const auto A = Graph.CreateTransientTexture({4,4,1,ERHIFormat::R8G8B8A8_UNorm,ColorUsage,"Test.First"});
        const auto Bkg = Graph.CreateTransientTexture({4,4,1,ERHIFormat::R8G8B8A8_UNorm,ColorUsage,"Test.Second"});
        const auto Depth = Graph.CreateTransientTexture({4,4,1,ERHIFormat::D32_SFloat,
            T::DepthStencilAttachment | T::Sampled,"Test.Depth"});
        FRDGRenderTargetBindingSlots Targets{};
        Targets[0] = {A,ERHILoadOp::Clear,ERHIStoreOp::Store,{1,0,0,1}};
        Targets[1] = {Bkg,ERHILoadOp::Clear,ERHIStoreOp::Store,{0,1,0,1}};
        Targets.DepthStencil = {Depth,ERHILoadOp::Clear,ERHIStoreOp::Store,.75f};
        if (!Graph.AddPass("Test.Snapshot",Targets,
            [&](IRDGPassBuilder& Pass,const FRHIRenderTargetLayout&) -> FRDGExecuteFn
        {
            // Detect illegal feedback before mutating Pass, including a
            // resolve destination which differs from the color attachment.
            FMaterialResources Alias;
            if (!Alias.Bind("SceneColor",A) || Alias.Bind("SceneColor",Bkg)
                || PrepareMaterialResources(Graph,Pass,Feedback,Alias,Targets)) return {};
            FRDGRenderTargetBindingSlots Multisample{};
            Multisample[0].ResolveTexture = A;
            if (PrepareMaterialResources(Graph,Pass,Feedback,Alias,Multisample)) return {};
            return [](const FRDGPassContext&) {};
        })) return Ctx.RequestAbort();

        constexpr std::array Faces{Blue,Red,Red,Red,Red,Red};
        const auto Upload = Graph.CreateTransientBuffer({sizeof(Faces),B::TransferSrc,M::CpuToGpu,"Test.CubeUpload"},
            std::as_bytes(std::span(Faces)));
        const auto Sky = Graph.CreateTransientTexture({1,1,1,ERHIFormat::R8G8B8A8_UNorm,T::TransferDst|T::Sampled,
            "Test.Sky",1,6,ERHITextureDimension::TextureCube});
        if (!Graph.AddPass("Test.SkyFaces",[=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Upload,ERHIBufferState::TransferSrc)
                || !Pass.WriteTexture(Sky,ERHITextureState::TransferDst)) return {};
            return [=](const FRDGPassContext& P)
            {
                FRHITextureCopyRegion Region{};
                Region.LayerCount = 6;
                P.CommandList.CopyBufferToTexture(P.GetRHIBuffer(Upload),P.GetRHITexture(Sky),Region);
            };
        })) return Ctx.RequestAbort();
        constexpr std::array Words{0u,23u};
        const auto Table = Graph.CreateTransientBuffer({sizeof(Words),B::Storage,M::CpuToGpu,"Test.Words"},
            std::as_bytes(std::span(Words)));

        auto& Resources = View->Resources;
        if (!Resources.Bind("Sky",Test==ECase::Dimension ? A : Sky)
            || !Resources.Bind("SceneDepth",Test==ECase::Depth ? A : Depth)
            || !Resources.Bind("Background",Test==ECase::Swap ? A : Bkg)
            || (Test!=ECase::NoFirst && !Resources.Bind("SceneColor",Test==ECase::Stale ? Previous : Test==ECase::Swap ? Bkg : A))
            || (Test==ECase::Kind && !Resources.Bind("LUT",Sky))
            || (Test!=ECase::Kind && Test!=ECase::Missing && !Resources.Bind("LUT",Table))) return Ctx.RequestAbort();
        Previous = A;
        Entered = true;
    }
};

void TestMaterialResources(FRun& Run)
{
    using E = EMaterialInput;
    FMaterialSource Source{.Name="Test.GraphRead"};
    Source.Inputs = {{"SceneColor",E::GraphTexture2D},{"Sky",E::GraphTextureCube},
                     {"SceneDepth",E::GraphDepth},{"LUT",E::GraphBuffer},{"Unused",E::GraphTexture2D}};
    Source.Surface = R"glsl(
        vec3 c = SampleGraph(SceneColor,mp.ScreenUV,0.).rgb;
        vec3 sky = SampleCube(Sky,vec3(1,0,0),0.).rgb;
        bool valid = ReadBuffer(LUT,1u)==23u && ReadBuffer(LUT,32u)==0u
            && abs(SampleDepth(SceneDepth,mp.ScreenUV)-.75)<.001 && sky.b>.99;
        surf.BaseColor = valid ? c : vec3(0,0,1);
    )glsl";
    FMaterialSourceError Error;
    const auto Program = CompileMaterialSurface(Source,Error);
    EXPECT(Program && Program->IsValid() && Program->Inputs().GraphResources==4
        && Program->TextureCount==0 && !Program->Find("Unused"));
    auto Invalid = Source;
    Invalid.Inputs[1].Type = E::GraphTexture2D;
    EXPECT(!CompileMaterialSurface(Invalid,Error) && Error.Field=="Sky");
    Invalid = Source;
    Invalid.Coverage = "alpha=SampleDepth(SceneDepth,uv);";
    EXPECT(!CompileMaterialSurface(Invalid,Error) && Error.Stage=="Coverage");
    auto Corrupt = *Program;
    Corrupt.Bindings.pop_back();
    EXPECT(!Corrupt.IsValid());
    Corrupt = *Program;
    Corrupt.Bindings[1].Type = E::GraphTexture2D;
    EXPECT(!Corrupt.IsValid());

    // Identical lowered GLSL but different semantic names. Coalescing these
    // assets by body alone makes both sections read the same snapshot.
    Source.Inputs[0].Name = "Background";
    Source.Surface.replace(Source.Surface.find("SceneColor"),10,"Background");
    const auto Other = CompileMaterialSurface(Source,Error);
    EXPECT(Other && Other->IsValid() && Other->Body==Program->Body);
    Source.Inputs[0].Name = "SceneColor";
    Source.Surface = "surf.BaseColor=SampleGraph(SceneColor,mp.ScreenUV,0.).rgb;";
    const auto Single = CompileMaterialSurface(Source,Error);
    FMaterialAsset Asset;
    EXPECT(Single && AppendMaterialResources(Asset,*Single) && Asset.Extensions.size()==1);
    FMaterialSnapshots Upstream;
    const FQuantizedGPUSceneFactory Factory;
    Upstream.Feedback = FMaterialPassBindingLayout::FromParameters<FWrongPassParameters>(Factory,true,{},&Asset);
    EXPECT(Upstream.Feedback.IsValid(true) && Upstream.Feedback.GetResourceFields().size()==1);
    EXPECT(Upstream.Feedback.GetVertexParameterBindings().size()==Factory.GetParameterFields().size());

    FSurface A{Left}, B{Right};
    A.Model = B.Model = ESurfaceModel::Unlit;
    A.Program = *Program;
    B.Program = *Other;
    FGeometry Geometry({A,B,{Override,{0,0,1,1}},{Coarse,{1,1,0,1}},{Ground,{0,1,1,1}}});
    auto& Host = Run.Assets.Renderer;
    struct FGuard
    {
        FRenderer& Renderer;
        bool Done{};
        ~FGuard() { if (!Done) Renderer.Shutdown(); }
    } Guard{Host};
    FRun::FScopedObserver Observer(Run,Geometry);
    EXPECT(Host.AttachExternalFeature(&Upstream) && Host.AttachExternalFeature(&Geometry));
    WaitForPrograms(Geometry,*Host.GetMaterial());
    const auto Compiles = Host.GetMaterial()->GetStats().ShaderCompileCount;
    auto& View = Run.View;
    View = {};
    View.Scene = BuildScene(EScene::All);
    View.Heights = {&Run.Assets.HeightImage,1};
    FVisibility Visibility{};
    using Test = FMaterialSnapshots::ECase;
    for (unsigned Mode=0; Mode<3; ++Mode)
    {
        Visibility.bShadeBinning = Mode==2;
        View.Visibility = Mode ? &Visibility : nullptr;
        // The scene contains both snapshot users as well as layers without
        // graph resources. A binding is required only for a selected layer.
        const auto Allowed = [&](unsigned Layer, FPixel L, FPixel R)
        {
            Upstream.Entered = false;
            const auto Job = Run.Enqueue(Layer,1,0);
            EXPECT(Upstream.Entered && Host.WaitForSubmissions() && Job.GetStatus()==ERDGSubmitStatus::Accepted);
            Run.Read(Job.Slot);
            Run.Pixel(-.18f,L);
            Run.Pixel( .18f,R);
        };
        const auto Rejected = [&](unsigned Layer)
        {
            Upstream.Entered = false;
            View.VisibilityMask = Layer;
            const auto Number = Run.Tasks.Frame()+1;
            EXPECT(Run.Tasks.Advance(Number).Frame==Number);
            EXPECT(!Host.RenderFrame(Run.Tasks,{.UserFrameData=&View}) && Upstream.Entered);
        };
        Upstream.Test = Test::NoBindings;
        Allowed(0u,Clear,Clear);
        Allowed(Cluster,Yellow,Yellow);
        Allowed(Landscape,Cyan,Cyan);
        Rejected(Static);
        Rejected(Skin);
        // The dynamic override removes just the left section's dependency.
        // The right section still samples Background, Sky, LUT and depth.
        Upstream.Test = Test::NoFirst;
        Allowed(Dynamic,Blue,Green);
        Rejected(Static);
        for (auto Case : {Test::Normal,Test::Missing,Test::Dimension,Test::Depth,Test::Kind,Test::Stale,Test::Swap})
        {
            Upstream.Test = Case;
            if (Case==Test::Normal || Case==Test::Swap)
                Allowed(Static,Case==Test::Swap ? Green : Red,Case==Test::Swap ? Red : Green);
            else Rejected(Static);
        }
    }
    EXPECT(Host.GetMaterial()->GetStats().ShaderCompileCount==Compiles && !Run.Assets.Device.GetCounters().ValidationErrors);
    View = {};
    EXPECT(Host.DetachExternalFeature(&Geometry) && Geometry.WasReleased() && Host.DetachExternalFeature(&Upstream));
    Guard.Done = true;
    std::printf("GPUDriven material graph reads direct/tile/pixel, shared cube, depth and table, per-view masks, 24 rejected, recompiles=0\n");
}
