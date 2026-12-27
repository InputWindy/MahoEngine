// Copyright (c) 2026 Maho Engine contributors.
#pragma once

void TestSurfaceModels(FRun& Run, std::optional<FGPUDrivenRenderFeature>& Feature)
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
    constexpr unsigned Rows = 4096;
    const auto Offset = static_cast<unsigned>(Surfaces.size());
    for (unsigned I = 0; I < Rows; ++I)
    {
        auto& S = Surfaces.emplace_back();
        S.Material = {90, I+1u};
        S.Color = {float(I%128*2)/255.f, float(I/128*8)/255.f, 1, 1};
        S.Model = ESurfaceModel::Unlit;
    }
    Feature.emplace(Surfaces);
    if (!Renderer.AttachExternalFeature(&*Feature))
        throw std::runtime_error(std::string(Feature->GetAttachError()));
    SurfaceAssets.Attached = &*Feature;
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
    const auto Draw = [&](unsigned Row, bool Resolve = false, float Layer = 0.f)
    {
        auto Scene = std::make_shared<FScene>(*Source);
        for (std::size_t I = Materials.size(); I < Surfaces.size(); ++I)
            Scene->Materials.push_back(Surfaces[I].Material);
        for (auto& C : Scene->Candidates)
        {
            if (C.VisibilityMask == Static) C.Draw.MaterialIndex = Layer ? 3 : Row;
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
    std::printf("GPUDriven materials=%u instances=%u warmup=%u graphs=%u cpu_submit_avg_us=%.2f\n",
        Rows, GridSize, Warmup, Frames, Us);
    View = {};
    EXPECT(SurfaceAssets.Release());
    EXPECT(!Assets.Device.GetCounters().ValidationErrors);
}
