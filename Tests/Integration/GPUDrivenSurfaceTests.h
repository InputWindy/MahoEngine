// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "GPUDrivenResolveProgramTests.h"

void TestSurfaceModels(FRun& Run, std::optional<FGeometry>& Feature)
{
    auto& Assets = Run.Assets;
    auto& Renderer = Assets.Renderer;
    EXPECT(!Assets.Probe && Assets.Attached == &*Feature && Renderer.DetachExternalFeature(&*Feature));
    Assets.Attached = nullptr;
    EXPECT(Feature->WasReleased());
    // This attachment owns one additional bindless texture. Detach before
    // retiring its slot on both normal exit and exception unwinding.
    FAssets SurfaceAssets{Assets.Device, Renderer};
    auto& OrmImage = SurfaceAssets.Albedo;
    OrmImage.Desc = {1,1,1,ERHIFormat::R8G8B8A8_UNorm,
        ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst, "Test.SurfaceORM"};
    OrmImage.Texture = Assets.Device.CreateTexture(OrmImage.Desc);
    constexpr FPixel OrmPixel{255,170,102,255};
    EXPECT(OrmImage.Texture.IsValid());
    EXPECT(Assets.Device.UploadTextureBlocking(OrmImage.Texture, std::as_bytes(std::span(OrmPixel))));
    OrmImage.BindlessIndex = Assets.Device.RegisterBindlessTexture(OrmImage.Texture);
    EXPECT(OrmImage.BindlessIndex != KInvalidBindlessIndex);
    std::vector<FSurface> Surfaces;
    for (auto ID : Materials)
    {
        const auto Model = ESurfaceModel(Surfaces.size());
        auto& S = Surfaces.emplace_back();
        S.Material = ID;
        S.Model = Model;
        S.Color = {1,0,0,1};
    }
    Surfaces[1].ShadowTint = {.35f,.6f,.2f};
    Surfaces[2].UVScaleOffset = {2,.5f,.1f,-.2f};
    Surfaces[2].Emission = {0,.25f,.5f};
    Surfaces[2].EmissionMap = Assets.Albedo;
    Surfaces[2].ORM = Assets.Albedo;
    FSurface Alpha{{3,1},{0,1,0,.25f}};
    Alpha.Blend = ESurfaceBlend::Masked;
    Alpha.Albedo = Assets.Albedo;
    Alpha.Model = ESurfaceModel::Unlit;
    Surfaces.push_back(Alpha);
    Alpha.Material = {3,2};
    Alpha.Color = {0,1,0,.5f};
    Alpha.Blend = ESurfaceBlend::Translucent;
    Surfaces.push_back(Alpha);
    Alpha.Material = {3,3};
    Alpha.Blend = ESurfaceBlend::Masked;
    Surfaces.push_back(Alpha);
    const auto OrmRow = static_cast<unsigned>(Surfaces.size());
    auto Mapped = Surfaces.front();
    Mapped.Material = {4,1};
    Mapped.ORM = OrmImage;
    Mapped.Roughness = .75f;
    Mapped.Metallic = .5f;
    Surfaces.push_back(Mapped);
    auto Reference = Surfaces.front();
    Reference.Material = {4,2};
    Reference.Roughness = .5f; // .75 * 170/255
    Reference.Metallic = .2f;  // .50 * 102/255
    Surfaces.push_back(Reference);
    const auto RedAlphaRow = static_cast<unsigned>(Surfaces.size());
    Alpha.Material = {4,3};
    Alpha.Color = {1,0,0,.5f};
    Alpha.Albedo = {};
    Alpha.Blend = ESurfaceBlend::Translucent;
    Surfaces.push_back(Alpha);
    const auto ProgramRow = static_cast<unsigned>(Surfaces.size());
    for (unsigned I = 0; I < 4; ++I)
    {
        auto& S = Surfaces.emplace_back();
        S.Material = {66,I+1u};
        S.Model = ESurfaceModel::Unlit;
        S.Custom0 = {0,.5f,.25f,0};
        S.Custom1 = {.25f,0,.25f,0};
        S.Program.Body = I == 0
            ? "surf.BaseColor = custom0.rgb * step(-0.9, mp.WorldPos.x); surf.Emissive = custom1.rgb;"
            : "surf.BaseColor = vec3(0,1,0) * step(-0.1, uv.x);";
        if (I == 2)
        {
            S.Program.Body = "surf = MahoDefaultSurface(); surf.BaseColor = vec3(0,1,0);";
            S.Blend = ESurfaceBlend::Translucent;
            S.Color.W = .5f;
        }
        if (I == 3) { S.Blend = ESurfaceBlend::Masked; S.Color.W = .1f; }
    }
    // A dormant program between active IDs needs a graph resource that
    // this scene intentionally does not provide. Its command stays empty.
    FMaterialSource Dormant{.Name="Test.DormantResolve"};
    Dormant.Inputs = {{"UnusedColor",EMaterialInput::GraphTexture2D}};
    Dormant.Surface = "surf.BaseColor=SampleGraph(UnusedColor,mp.ScreenUV,0.).rgb;";
    FMaterialSourceError SourceError;
    const auto Unused = CompileMaterialSurface(Dormant,SourceError);
    EXPECT(Unused);
    auto& NoCandidates = Surfaces.emplace_back();
    NoCandidates.Material = {67,1};
    NoCandidates.Program = *Unused;
    constexpr unsigned Rows = 4096, Programs = 32;
    const auto Offset = static_cast<unsigned>(Surfaces.size());
    for (unsigned I = 0; I < Rows; ++I)
    {
        auto& S = Surfaces.emplace_back();
        S.Material = {90, I+1u};
        S.Custom0 = {float(I%128*2)/255.f, float(I/128*8)/255.f, 1, 1};
        // The 32 bodies use different response curves. Each has 128
        // instances and must reconstruct the same blue reference channel.
        const auto Gain = I % Programs + 1;
        S.Custom1 = {0,0,1.f/float(Gain),0};
        S.Program.Body = "surf.BaseColor = vec3(custom0.xy, 0); ";
        S.Program.Body += I%2 ? "surf.Emissive.b = " : "surf.BaseColor.b = ";
        S.Program.Body += "custom1.b * " + std::to_string(Gain) + ".0;";
        S.Model = ESurfaceModel::Unlit;
    }
    Feature.emplace(Surfaces);
    if (!Renderer.AttachExternalFeature(&*Feature))
        throw std::runtime_error(std::string(Feature->GetAttachError()));
    SurfaceAssets.Attached = &*Feature;
    FRun::FScopedObserver Observer{Run,*Feature};
    WaitForPrograms(*Feature, *Renderer.GetMaterial());
    TestDepthCaptures(Run, Surfaces);
    const auto Source = BuildScene(EScene::All);
    auto& View = Run.View;
    View = {};
    View.Heights = {&Assets.HeightImage,1};
    FLighting Light{};
    Light.SkySH[0] = {1,1,1};
    Light.Camera = {-.18f,0,1.5f};
    FVisibility Raster{};
    const auto Draw = [&](unsigned Row, bool Resolve = false, float Layer = 0.f, unsigned Background = 3)
    {
        auto Scene = std::make_shared<FScene>(*Source);
        for (std::size_t I = Materials.size(); I < Surfaces.size(); ++I)
            Scene->Materials.push_back(Surfaces[I].Material);
        for (auto& C : Scene->Candidates)
        {
            if (C.VisibilityMask == Static) C.Draw.MaterialIndex = Layer ? Background : Row;
            if (Layer && C.VisibilityMask == Dynamic)
            {
                C.Draw.MaterialIndex = Row;
                Scene->Objects[C.Draw.ObjectIndex].World[14] = Layer;
                C.Center[2] = Layer;
            }
        }
        View.Scene = std::move(Scene);
        View.Visibility = Resolve ? &Raster : nullptr;
        const auto G = Run.Enqueue(Layer ? Static|Dynamic : unsigned(Static), 1, 0);
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus() == ERDGSubmitStatus::Accepted);
        Run.Read(G.Slot);
        FPixel Result{};
        std::memcpy(Result.data(), Run.Pixels.data()+(Side/2*Side + unsigned(.41f*Side))*4,4);
        return Result;
    };
    View.Lighting = &Light;
    const auto A = Draw(ProgramRow), B = Draw(ProgramRow+1);
    const auto Compiles = Renderer.GetMaterial()->GetStats().ShaderCompileCount;
    const auto Id = Surfaces[ProgramRow].Material;
    EXPECT(!Feature->SetSurfaceData({}, {}, {}));
    EXPECT(!Feature->SetSurfaceData(Surfaces[0].Material, {}, {})); // no authored inputs
    EXPECT(!Feature->SetSurfaceData(Id, {NAN,0,0,0}, {}));
    EXPECT(Draw(ProgramRow) == A);
    EXPECT(Feature->SetSurfaceData(Id,{1,0,0,0},{}));
    EXPECT(Draw(ProgramRow,true) == Red && Draw(ProgramRow) == Red);
    EXPECT(Feature->SetSurfaceData(Id,Surfaces[ProgramRow].Custom0,Surfaces[ProgramRow].Custom1));
    EXPECT(Renderer.GetMaterial()->GetStats().ShaderCompileCount == Compiles);
    EXPECT(A[0] == 64 && A[1] >= 127 && A[1] <= 128 && A[2] >= 127 && A[2] <= 128);
    EXPECT(B[0] == 0 && B[1] == 255 && B[2] == 0);
    for (bool Compact : {false,true})
    {
        Raster.bShadeBinning = Compact;
        EXPECT(A == Draw(ProgramRow,true) && B == Draw(ProgramRow+1,true));
    }
    Raster = {};
    const auto Blended = Draw(ProgramRow+2, false, .8f);
    EXPECT(Blended[0] >= 126 && Blended[1] >= 126 && Blended[2] == 0);
    EXPECT(Draw(ProgramRow+3) != B);
    std::printf("GPUDriven authored surfaces direct/resolve/compact A=%u,%u,%u B=%u,%u,%u alpha=%u,%u\n",
        A[0],A[1],A[2],B[0],B[1],B[2],Blended[0],Blended[1]);
    std::array<FPixel,5> Pixels{};
    for (unsigned I = 0; I < Pixels.size(); ++I)
    {
        Pixels[I] = Draw(I);
        EXPECT(Pixels[I] == Draw(I,true));
    }
    std::printf("GPUDriven models default=%u toon=%u foliage=%u,%u,%u unlit=%u water=%u\n",
        Pixels[0][0],Pixels[1][0],Pixels[2][0],Pixels[2][1],Pixels[2][2],Pixels[3][0],Pixels[4][0]);
    EXPECT(Pixels[0][0] >= 71 && Pixels[0][0] <= 73 && Pixels[1][0] < Pixels[0][0]);
    EXPECT(Pixels[2][0] == 0 && Pixels[2][1] == 64 && Pixels[2][2] == 128);
    EXPECT(Pixels[3] == Red && Pixels[4][0] > 0 && Pixels[4][0] < 30);
    // The sky term isolates metallic. A head-on specular highlight also
    // exposes a wrong roughness. Compare each path to the scalar material.
    const auto Ambient = Draw(OrmRow + 1);
    EXPECT(Ambient[0] >= 57 && Ambient[0] <= 59);
    EXPECT(Draw(OrmRow) == Ambient && Draw(OrmRow,true) == Ambient);
    View.Sun[3] = .5f;
    const auto Highlight = Draw(OrmRow + 1);
    EXPECT(Highlight[0] > Ambient[0] && Highlight[1] > 0);
    EXPECT(Draw(OrmRow) == Highlight && Draw(OrmRow,true) == Highlight);
    View.Sun[3] = 0;
    for (bool Deferred : {false,true})
    for (bool Resolve : {false,true})
    {
        View.Lighting = Deferred ? &Light : nullptr;
        EXPECT(Draw(5,Resolve,.8f) == Red);   // masked out against an opaque background
        EXPECT(Draw(7,Resolve,.8f) == Green); // alpha equal to the cutoff is retained
        EXPECT(Draw(6,Resolve,.2f) == Red);   // behind opaque
        const auto Mixed = Draw(6,Resolve,.8f);
        EXPECT(Mixed[0] >= 127 && Mixed[0] <= 128 && Mixed[1] >= 127 && Mixed[1] <= 128 && !Mixed[2]);
    }
    // Two partially transparent draws. Changing depth, not submission order,
    // must swap the front layer. Equal-depth ties repeat across both slots.
    View.Lighting = &Light;
    for (bool Resolve : {true, false})
    {
        const auto Near = Draw(6, Resolve, .8f, RedAlphaRow);
        const auto Far = Draw(6, Resolve, .2f, RedAlphaRow);
        std::printf("GPUDriven layers resolve=%d near=%u,%u,%u far=%u,%u,%u\n", int(Resolve),
            Near[0], Near[1], Near[2], Far[0], Far[1], Far[2]);
        EXPECT(Near[0] == 64 && Near[1] >= 127 && Near[1] <= 128 && !Near[2]);
        EXPECT(Far[0] >= 127 && Far[0] <= 128 && Far[1] == 64 && !Far[2]);
        const auto Tie = Draw(6, Resolve, .5f, RedAlphaRow);
        EXPECT(Tie == Near || Tie == Far);
        for (unsigned I = 0; I < 5; ++I) EXPECT(Draw(6, Resolve, .5f, RedAlphaRow) == Tie);
    }
    // Reject a bad handoff at its consumer, even when the replacement texture
    // is a valid colour attachment. A subsequent well-formed graph recovers.
    struct FReplace final : IRenderFeature
    {
        int Mode = 0;
        bool Entered = false;
        std::string_view GetName() const noexcept override { return "Test.ReplaceScene"; }
        std::int32_t GetOrder() const noexcept override { return Mode == 0 ? 150 : 350; }
        void OnRecord(const FRenderFrameContext& Ctx) override
        {
            auto& Images = Ctx.Blackboard->Find<FRenderViews>()->Main;
            auto& G = Images.GBuffer;
            Entered = true;
            if (Mode == 0) G.NormalRoughness = G.BaseColorMetallic;
            if (Mode == 1) Images.SceneColor.Texture = G.BaseColorMetallic;
            if (Mode == 2) Images.SceneColor.Texture = Ctx.Builder.CreateTransientTexture({Side,Side,1,
                ERHIFormat::R8G8B8A8_UNorm, ERHITextureUsage::Sampled | ERHITextureUsage::ColorAttachment, "Bad.LDR"});
            if (Mode == 3) Images.SceneColor.Alpha = ERenderAlpha::Premultiplied;
        }
    } Replace;
    for (int I = 0; I < 4; ++I)
    {
        Replace.Mode = I;
        Replace.Entered = false;
        EXPECT(Renderer.AttachExternalFeature(&Replace));
        const auto Number = Run.Tasks.Frame() + 1;
        EXPECT(Run.Tasks.Advance(Number).Frame == Number);
        const auto Rejected = Renderer.RenderFrame(Run.Tasks, {.UserFrameData = &View});
        EXPECT(Renderer.DetachExternalFeature(&Replace));
        EXPECT(Replace.Entered && !Rejected);
        EXPECT(Draw(6, false, .8f, RedAlphaRow)[0] == 64);
    }
    // Exercise sparse physical row numbers, not just four reused values.
    // All 4096 populated bins must survive the multi-block prefix scan.
    auto Grid = std::make_shared<FScene>(*BuildScene(EScene::Grid));
    for (std::size_t I = Materials.size(); I < Surfaces.size(); ++I)
        Grid->Materials.push_back(Surfaces[I].Material);
    for (auto& C : Grid->Candidates) C.Draw.MaterialIndex = Offset + C.Draw.ObjectIndex % Rows;
    Raster.bShadeBinning = true;
    View = {};
    View.Scene = Grid;
    View.Visibility = &Raster;
    CheckResolvePrograms(Run, Raster, Rows, Programs);
    constexpr unsigned Warmup = 72, Frames = 64;
    for (unsigned I = 0; I < Warmup; ++I) Run.Enqueue(Instances, 1, 0);
    EXPECT(Renderer.WaitForSubmissions());
    const auto Counters = Assets.Device.GetCounters();
    FRHIResourceInspectStats Before{}, After{};
    Assets.Device.GetResourceInspectStats(Before);
    const auto Initial = Renderer.GetRDG()->GetTransientStats();
    std::array<FRDGExecution,Frames> Submitted;
    const auto Begin = std::chrono::steady_clock::now();
    for (auto& G : Submitted) G = Run.Enqueue(Instances, 1, 0);
    EXPECT(Renderer.WaitForSubmissions());
    const auto Us = std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-Begin).count()/Frames;
    Assets.Device.GetResourceInspectStats(After);
    Run.CheckSteady("material-table", Before, After, Initial, Renderer.GetRDG()->GetTransientStats(),
        Counters, Submitted);
    Run.Read(Submitted.back().Slot);
    std::array<unsigned,Rows> Seen{};
    for (std::size_t I = 0; I < Run.Pixels.size(); I += 4)
    {
        const auto R = std::to_integer<unsigned>(Run.Pixels[I]);
        const auto G = std::to_integer<unsigned>(Run.Pixels[I+1]);
        EXPECT(!(R%2) && !(G%8) && Run.Pixels[I+2]==std::byte{255} && Run.Pixels[I+3]==std::byte{255});
        ++Seen[R/2 + G/8*128];
    }
    EXPECT(std::ranges::all_of(Seen, [](unsigned N){return N==4;}));
    const auto ReferencePixels = Run.Pixels;
    const auto BeforeEdits = Renderer.GetMaterial()->GetStats().ShaderCompileCount;
    const auto Edit = [&](bool Reset)
    {
        const auto Start = std::chrono::steady_clock::now();
        for (unsigned I = 0; I < Rows; ++I)
        {
            const auto& S = Surfaces[Offset + I];
            EXPECT(Feature->SetSurfaceData(S.Material, Reset ? S.Custom0 : FVec4{},
                Reset ? S.Custom1 : FVec4{}));
        }
        return std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now() - Start).count();
    };
    const auto EditUs = Edit(false);
    const auto Black = Run.Enqueue(Instances, 1, 0);
    const auto RestoreUs = Edit(true);
    const auto Restored = Run.Enqueue(Instances, 1, 0);
    EXPECT(Black.Slot != Restored.Slot && Renderer.WaitForSubmissions());
    EXPECT(Black.GetStatus()==ERDGSubmitStatus::Accepted && Restored.GetStatus()==ERDGSubmitStatus::Accepted);
    Run.Read(Black.Slot);
    for (std::size_t I = 0; I < Run.Pixels.size(); ++I)
        EXPECT(Run.Pixels[I] == ((I % 4 == 3) ? std::byte{255} : std::byte{0}));
    Run.Read(Restored.Slot);
    EXPECT(Run.Pixels == ReferencePixels && Renderer.GetMaterial()->GetStats().ShaderCompileCount == BeforeEdits);
    std::printf("GPUDriven materials=%u programs=%u instances=%u warmup=%u graphs=%u cpu_submit_avg_us=%.2f "
        "change_us=%.2f restore_us=%.2f recompiles=0\n", Rows, Programs, GridSize, Warmup, Frames, Us, EditUs, RestoreUs);
    View = {};
    EXPECT(SurfaceAssets.Release());
    TestMaskedOnlyResolve(Run);
    EXPECT(!Assets.Device.GetCounters().ValidationErrors);
}
