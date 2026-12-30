// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// A project can add a response without changing the material plugin, the
// GBuffer decoder, the shadow pipeline or either reservoir pass.
struct FTestShading
{
    static constexpr std::array Models{
        ClearCoatModel, AnisotropicModel,
        FMaterialShadingModel{"Layered",2,
            "return mix(Direct_Ink(s,L,radiance),Direct_ClearCoat(s,L,radiance),GetPayload(1).w-4.);",
            "return mix(Indirect_Ink(s,incident,reflected),Indirect_ClearCoat(s,incident,reflected),GetPayload(1).w-4.);"},
        FMaterialShadingModel{"Ink",2,
            "return radiance*GetPayload(0).xyz;",
            "return GetPayload(1).xyz;"}
    };
};

void TestProjectShading(FRun& Run, FBothLights& StandardLights, FLightingFeature& StandardLighting)
{
    using FStage = TGeometryTraits<Translucency::FAlphaTraits,true,false,FTestShading>;
    using FObjects = TGeometryRenderFeature<FStage>;
    using FPaths = TLightCullingTraits<true,true,FTestShading>;
    using FCull = TLightCullingRenderFeature<FPaths>;
    using FLit = TLightingRenderFeature<TDeferredLightingTraits<FPaths,Sh::TShadowPipeline<>,FGI>>;
    using FGrid = TLightCullingTraits<true,false>;
    using FGridFeature = TLightCullingRenderFeature<FGrid>;
    using FGridLighting = TLightingRenderFeature<TDeferredLightingTraits<FGrid,Sh::TShadowPipeline<>,FGI,FTestShading>>;
    static_assert(std::is_same_v<FGrid, TLightCullingTraits<true,false,FTestShading>>);
    static_assert(!std::is_same_v<FPaths, FLightPaths>);
    static_assert(FRenderer::SupportsPipeline<FObjects,FSelectionFeature,FRasterFeature,FHZBFeature,
        FRetestFeature,FAlphaFeature,TGIRenderFeature<FGI>,FGridFeature,FGridLighting>());
    static_assert(!FRenderer::SupportsPipeline<FGeometry,FSelectionFeature,FRasterFeature,FHZBFeature,
        FRetestFeature,FAlphaFeature,TGIRenderFeature<FGI>,FGridFeature,FGridLighting>());
    static_assert(FStage::Requirements.MinColorAttachments==5);
    static_assert(TGeometryTraits<void,true,true,FTestShading>::Requirements.MinColorAttachments==6);
    static_assert(TGeometryTraits<>::Requirements.MinColorAttachments==3);
    static_assert(FRenderer::SupportsPipeline<FObjects,FSelectionFeature,FRasterFeature,FHZBFeature,
        FRetestFeature,FAlphaFeature,TGIRenderFeature<FGI>,FCull,FLit>());
    static_assert(!FRenderer::SupportsPipeline<FGeometry,FSelectionFeature,FRasterFeature,FHZBFeature,
        FRetestFeature,FAlphaFeature,TGIRenderFeature<FGI>,FCull,FLit>());
    auto& Renderer = Run.Assets.Renderer;
    auto& Device = Run.Assets.Device;
    const auto Before = Renderer.GetMaterial()->GetStats();
    auto Changed = FTestShading::Models;
    EXPECT(MaterialLighting::Validate(Changed));
    const auto Baseline = MaterialLighting::Signature(Changed);
    Changed[2].ProbeReflection = true;
    EXPECT(MaterialLighting::Validate(Changed) && MaterialLighting::Signature(Changed) != Baseline);
    Changed = FTestShading::Models;
    Changed[2].BackWeight = "return GetPayload(0).x;";
    EXPECT(MaterialLighting::Validate(Changed) && MaterialLighting::Signature(Changed) != Baseline);
    Changed[2].BackWeight = "return GetPayload(2).x;";
    EXPECT(!MaterialLighting::Validate(Changed));
    Changed = FTestShading::Models;
    Changed[2].SunDiffusion = "return GetPayload(1);";
    EXPECT(MaterialLighting::Validate(Changed) && MaterialLighting::Signature(Changed) != Baseline);
    Changed[2].SunDiffusion = "return GetPayload(2);";
    EXPECT(!MaterialLighting::Validate(Changed));
    Changed = FTestShading::Models;
    Changed[2].Indirect = "return s.base;";
    EXPECT(MaterialLighting::Signature(Changed) != MaterialLighting::Signature(FTestShading::Models));
    Changed[2].Direct = "return GetPayload(2).xyz;";
    EXPECT(!MaterialLighting::Validate(Changed));
    Changed[2] = Changed[0];
    EXPECT(!MaterialLighting::Validate(Changed));
    FSurface S{Left};
    S.Model = "Missing";
    const auto Reject = [&]
    {
        FObjects Invalid({S});
        EXPECT(!Renderer.AttachExternalFeature(&Invalid) && !Invalid.GetAttachError().empty());
        const auto After = Renderer.GetMaterial()->GetStats();
        EXPECT(Before.MaterialCount==After.MaterialCount && Before.ShadingModelCount==After.ShadingModelCount);
    };
    Reject();
    S.Model = "";
    Reject();
    S.Model = "Ink";
    S.Program.Body = "SetPayload(2,custom0);";
    Reject();
    S.Program.Body = "SetPayload(int(custom0.x),custom1);";
    Reject();
    S.Program.Body = "SetShadingModel(FSurfaceModel(1000u));";
    Reject();

    // Project shader, layered coat and brushed metal share the same authored
    // body and PSO. Adjacent pixels on the other section remain stock Unlit.
    S.Custom0 = {1,0,0,0};
    S.Custom1 = {0,0,1,0};
    S.Program.Body = R"glsl(
        SetPayload(0,custom0);
        SetPayload(1,custom1);
        if (custom1.w >= 4.) SetShadingModel(Model_Layered);
        if (custom1.w == 1. || custom1.w >= 4.) {
            if (custom1.w == 1.) SetShadingModel(Model_ClearCoat);
            surf.BaseColor = vec3(0.);
            surf.Roughness = .8;
        }
        if (custom1.w == 2.) {
            SetShadingModel(Model_Anisotropic);
            surf.Metallic = 1.;
            surf.BaseColor = vec3(.3);
            surf.Roughness = .5;
        }
        if (custom1.w == 3. && mp.WorldPos.y > 0.) {
            SetShadingModel(Model_ClearCoat);
            surf.BaseColor = vec3(0.);
        }
)glsl";
    FSurface Adjacent{Right,{0,1,0,1}};
    Adjacent.Model = ESurfaceModel::Unlit;
    FObjects Objects({S,Adjacent,{Override},{Coarse},{Ground}});
    FCull Cull;
    FLit Lighting;
    struct FCorrupt final : IRenderFeature
    {
        unsigned Case{};
        bool Entered{};
        std::string_view GetName() const noexcept override { return "Test.ShadingMismatch"; }
        std::int32_t GetOrder() const noexcept override { return Case == 3 ? 190 : 155; }
        void OnRecord(const FRenderFrameContext& Ctx) override
        {
            auto& G = Ctx.Blackboard->Find<FRenderViews>()->Main.GBuffer;
            Entered = true;
            if (Case == 0) G.Attributes[1] = G.Attributes[0];
            if (Case == 1) G.Attributes[1] = {};
            if (Case == 2) ++G.ShadingSignature[1];
            if (Case == 3) std::swap(G.Attributes[0],G.Attributes[1]);
        }
    };
    FCorrupt Corrupt;
    // Shutdown has to precede feature destruction on an assertion failure.
    struct FGuard
    {
        FRenderer& Host;
        bool Clean = false;
        ~FGuard() { if (!Clean) Host.Shutdown(); }
    } Guard{Renderer};
    EXPECT(Renderer.AttachExternalFeature(&Objects));
    WaitForPrograms(Objects,*Renderer.GetMaterial());
    auto& View = Run.View;
    FLighting Light{};
    FVisibility Visibility{};
    View = {};
    View.Scene = BuildScene(EScene::All);
    View.Heights = {&Run.Assets.HeightImage,1};
    View.Lighting = &Light;
    View.VisibilityMask = Static;
    View.Sun = {0,0,1,1};
    Light.Camera = {-.18f,0,1.5f};
    // External assembly can bypass static wiring. It must still fail before
    // submission when the decoder and producer signatures disagree.
    const auto Number = Run.Tasks.Frame()+1;
    EXPECT(Run.Tasks.Advance(Number).Frame==Number);
    EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&View}));
    EXPECT(Renderer.DetachExternalFeature(&StandardLighting));
    EXPECT(Renderer.DetachExternalFeature(&StandardLights));
    EXPECT(Renderer.AttachExternalFeature(&Cull));
    EXPECT(Renderer.AttachExternalFeature(&Lighting));

    const auto At = [&](unsigned Y)
    {
        FPixel Result{};
        std::memcpy(Result.data(),Run.Pixels.data()+(Y*Side+unsigned(.41f*Side))*sizeof(FPixel),sizeof(FPixel));
        return Result;
    };
    const auto Draw = [&](bool Resolve)
    {
        View.Visibility = Resolve ? &Visibility : nullptr;
        const auto Job = Run.Enqueue(Static,1,0);
        EXPECT(Renderer.WaitForSubmissions() && Job.GetStatus()==ERDGSubmitStatus::Accepted);
        Run.Read(Job.Slot);
        Run.Pixel(.18f, Green);
        return At(Side/2);
    };
    const auto Compiles = Renderer.GetMaterial()->GetStats().ShaderCompileCount;
    constexpr FPixel Magenta{255,0,255,255};
    EXPECT(Draw(false)==Magenta && Draw(true)==Magenta);
    for (unsigned I=0; I<4; ++I)
    {
        // Only a real reservoir consumes these images before the resolve.
        // Swapping two valid handles between the two reads must still fail.
        const FLocalLight Probe{{-.18f,0,-.5f},3};
        if (I == 3)
        {
            Light.Lights = {&Probe,1};
            Light.Path = ELightPath::MegaLights;
        }
        Corrupt.Entered = false;
        Corrupt.Case = I;
        const auto Id = Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(Id).Frame==Id);
        EXPECT(Renderer.AttachExternalFeature(&Corrupt));
        const auto Job = Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&View});
        EXPECT(Renderer.DetachExternalFeature(&Corrupt));
        Light.Lights = {};
        Light.Path = ELightPath::Clustered;
        EXPECT(Corrupt.Entered && !Job && Draw(false)==Magenta);
    }
    Visibility.bShadeBinning = true;
    EXPECT(Draw(true)==Magenta);
    View.Sun[3] = 0;
    EXPECT(Draw(false)==Blue && Draw(true)==Blue);

    // A back light is deliberately valid for Ink. A default BRDF used by
    // RIS would assign zero probability, producing a black result here.
    EXPECT(Objects.SetSurfaceData(Left,{1,0,0,0},{}));
    const FLocalLight Local{{-.18f,0,-.5f},3,{.5f,.5f,.5f}};
    Light.Lights = {&Local,1};
    const auto Clustered = Draw(false);
    EXPECT(Clustered[0]>=123 && Clustered[0]<=126 && !Clustered[1] && !Clustered[2]);
    EXPECT(Clustered==Draw(true));
    Light.Path = ELightPath::MegaLights;
    Light.Mega = {8,5,1,718};
    const auto Reservoir = Draw(true);
    EXPECT(std::abs(int(Clustered[0])-Reservoir[0])<=1 && !Reservoir[1] && !Reservoir[2]);
    Light.Lights = {};
    View.Sun = {0,0,1,1};
    EXPECT(Objects.SetSurfaceData(Left,{0,.25f,0,0},{0,0,1,1}));
    const auto Bare = Draw(false);
    EXPECT(Objects.SetSurfaceData(Left,{1,.25f,0,0},{0,0,1,1}));
    const auto Coat = Draw(false);
    EXPECT(Coat[0]>Bare[0]+60 && Draw(true)==Coat);
    // This model is declared before Ink. Blend the two independent responses
    // from one program and check the direct and indirect terms separately.
    EXPECT(Objects.SetSurfaceData(Left,{1,.25f,0,0},{0,0,1,4.5f}));
    const auto Layered = Draw(false);
    EXPECT(Layered==Draw(true) && std::abs(2*Layered[0]-255-Coat[0])<=2);
    EXPECT(std::abs(2*Layered[1]-64-Coat[1])<=2 && std::abs(2*Layered[2]-255-Coat[2])<=2);
    EXPECT(Objects.SetSurfaceData(Left,{1,.25f,0,0},{1,0,0,1}));
    const auto Bent = Draw(true);
    EXPECT(Bent[0]+60<Coat[0]);
    View.Sun = {.6f,0,.8f,1};
    EXPECT(Objects.SetSurfaceData(Left,{1,0,0,.9f},{0,0,0,2}));
    const auto Along = Draw(false);
    EXPECT(Draw(true)==Along);
    EXPECT(Objects.SetSurfaceData(Left,{0,1,0,.9f},{0,0,0,2}));
    const auto Across = Draw(true);
    EXPECT(Along[0]>Across[0]+20 && Draw(false)==Across);
    EXPECT(Objects.SetSurfaceData(Left,{1,.25f,0,0},{0,0,1,3}));
    Draw(true);
    EXPECT((At(Side/2-8)[2]==255) != (At(Side/2+8)[2]==255));
    // Directional-only mode, with identical model code but no deferred pass.
    View.Lighting = nullptr;
    EXPECT(Objects.SetSurfaceData(Left,{1,0,0,0},{}));
    EXPECT(Draw(false)==Red && Draw(true)==Red);
    View.Lighting = &Light;

    constexpr unsigned Warmup=72, Frames=48;
    for (unsigned I=0; I<Warmup; ++I) Run.Enqueue(Static,1,0);
    EXPECT(Renderer.WaitForSubmissions());
    const auto Counters = Device.GetCounters();
    FRHIResourceInspectStats Initial{}, Final{};
    Device.GetResourceInspectStats(Initial);
    const auto Pool = Renderer.GetRDG()->GetTransientStats();
    std::array<FRDGExecution,Frames> Submitted;
    const auto Begin = std::chrono::steady_clock::now();
    for (auto& Job : Submitted) Job = Run.Enqueue(Static,1,0);
    EXPECT(Renderer.WaitForSubmissions());
    const auto Us = std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-Begin).count()/Frames;
    Device.GetResourceInspectStats(Final);
    Run.CheckSteady("model-payload",Initial,Final,Pool,Renderer.GetRDG()->GetTransientStats(),Counters,Submitted);
    Run.Read(Submitted.back().Slot);
    Run.Pixel(-.18f,Red);
    EXPECT(Renderer.GetMaterial()->GetStats().ShaderCompileCount==Compiles);
    std::printf("GPUDriven models mrt=5 payload_bytes=16 cluster=%u reservoir=%u coat=%u->%u bent=%u "
                "anisotropic=%u/%u layered=%u/%u/%u steady_cpu_submit_us=%.2f recompiles=0\n",
                Clustered[0],Reservoir[0],Bare[0],Coat[0],Bent[0],Along[0],Across[0],
                Layered[0],Layered[1],Layered[2],Us);
    View = {};
    EXPECT(Renderer.DetachExternalFeature(&Lighting) && Renderer.DetachExternalFeature(&Cull));
    EXPECT(Renderer.DetachExternalFeature(&Objects) && Objects.WasReleased());
    EXPECT(Renderer.AttachExternalFeature(&StandardLights));
    EXPECT(Renderer.AttachExternalFeature(&StandardLighting));
    EXPECT(Before.ShadingModelCount==Renderer.GetMaterial()->GetStats().ShadingModelCount);
    EXPECT(Device.GetCounters().ValidationErrors==0);
    Guard.Clean=true;
}
