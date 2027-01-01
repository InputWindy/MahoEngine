// Copyright (c) 2026 Maho Engine contributors.
// With or without a visibility request, terrain uses its direct heightfield pass.
void TestLandscapeLayers(FRun& Run)
{
    auto& Device = Run.Assets.Device;
    auto& Renderer = Run.Assets.Renderer;
    using E = EMaterialInput;
    FMaterialSource Source;
    Source.Name = "Layered terrain";
    Source.Inputs = {{"Tint", E::Float3}, {"DetailMap", E::Texture2D}, {"DebugORM", E::Float}};
    Source.Surface = "surf.BaseColor = mix(surf.BaseColor,vec3(ao,surf.Roughness,surf.Metallic),GetValue(DebugORM));";
    const std::array Layers{
        FLandscapeLayer{0,"surf.BaseColor = GetValue(Tint); ao = 0.; surf.Roughness = 1.; surf.Metallic = 0.;"},
        FLandscapeLayer{1,"surf.BaseColor = vec3(0,1,0); ao = 1.; surf.Roughness = 0.; surf.Metallic = 0.;"},
        FLandscapeLayer{2,"surf.BaseColor = vec3(0,0,1);"},
        FLandscapeLayer{3,"surf.BaseColor = SampleGrad(DetailMap,uv*2.,dx*2.,dy*2.).rgb;"},
        FLandscapeLayer{4,"surf.BaseColor = vec3(1,1,0);"}};
    FMaterialSourceError Diagnostic;
    const auto Program = CompileLandscapeMaterial(Source, Layers, 2, Diagnostic);
    if (!Program) std::fprintf(stderr, "%s\n", Diagnostic.Message().c_str());
    EXPECT(Program && Program->Program.TextureCount == 3 && Program->Controls.size() == 2);
    EXPECT(Program->Controls[0].Mask == 15 && Program->Controls[1].Mask == 1);
    EXPECT(!CompileLandscapeMaterial(Source, Layers, Layers.size(), Diagnostic));
    auto Bad = Layers;
    Bad[1].WeightChannel = 0;
    EXPECT(!CompileLandscapeMaterial(Source, Bad, 2, Diagnostic));
    Bad[1].WeightChannel = 12;
    EXPECT(!CompileLandscapeMaterial(Source, Bad, 2, Diagnostic));
    Bad[1] = {1, "surf.BaseColor = GetValue(Undeclared);"};
    EXPECT(!CompileLandscapeMaterial(Source, Bad, 2, Diagnostic) && Diagnostic.Field == "Undeclared");
    for (const char* Body : {"return;", "SetPayload(A, vec4(1));", "SetShadingModel(X);", "} {", "/*"})
    {
        Bad[1] = {1, Body};
        EXPECT(!CompileLandscapeMaterial(Source, Bad, 2, Diagnostic));
    }
    Bad[1] = {1, "/* return; */ surf.BaseColor = vec3(0); // }"};
    EXPECT(CompileLandscapeMaterial(Source, Bad, 2, Diagnostic));

    // UV0 covers the whole tile, while UV1 belongs to the height atlas.
    // Two paint atlases pack the same tiles in opposite order.
    Source.Name = "Packed terrain";
    Source.Inputs.push_back({"PaintWindow", E::Float4});
    Source.Inputs.push_back({"MaskWindow", E::Float4});
    const std::array<std::string_view, 2> Windows{"PaintWindow", "MaskWindow"};
    const auto Packed = CompileLandscapeMaterial(Source, Layers, 2, Windows, Diagnostic);
    EXPECT(Packed && Packed->Program.TextureCount == Program->Program.TextureCount);
    EXPECT(!CompileLandscapeMaterial(Source, Layers, 2, std::span(Windows).first(1), Diagnostic));
    for (auto Name : {"Tint", "Absent", "DetailMap"})
    {
        auto Invalid = Windows;
        Invalid[0] = Name;
        EXPECT(!CompileLandscapeMaterial(Source, Layers, 2, Invalid, Diagnostic));
    }
    auto Mixed = Windows;
    Mixed[1] = {};
    const auto Partial = CompileLandscapeMaterial(Source, Layers, 2, Mixed, Diagnostic);
    EXPECT(Partial && Partial->Program.Find("PaintWindow") && !Partial->Program.Find("MaskWindow"));
    constexpr FLandscapeWeightRegion Start{0,0,2,1}, End{2,0,2,1}, Point{0,0,1,1};
    static_assert(Start.ScaleBias(4,1) == FShaderFloat4{.25f,0,.125f,.5f});
    static_assert(End.ScaleBias(4,1) == FShaderFloat4{.25f,0,.625f,.5f});
    static_assert(FLandscapeWeightRegion{2,1,1,3}.ScaleBias(4,4) == FShaderFloat4{0,.5f,.625f,.375f});
    static_assert(!Start.ScaleBias(0,1) && !Start.ScaleBias(4,0) && !End.ScaleBias(3,1));
    static_assert(!Point.ScaleBias((1u << 23) + 1u,1));
    static_assert(!FLandscapeWeightRegion{0,0,0,1}.ScaleBias(4,1));
    static_assert(!FLandscapeWeightRegion{1,1,1,UINT32_MAX}.ScaleBias(4,4));
    static_assert(!FLandscapeWeightRegion{UINT32_MAX,0,2,1}.ScaleBias(4,1));

    std::optional<FGeometry> Geometry;
    FCountProbe Counts;
    FAssets Atlas{Device, Renderer};
    FAssets First{Device, Renderer}, Second{Device, Renderer}, Third{Device, Renderer}, Owned{Device, Renderer};
    Owned.Upload();
    const auto Control = [&](FSurfaceImage& Image, const std::array<FPixel, 4>& Pixels)
    {
        Image.Desc = {4, 1, 1, ERHIFormat::R8G8B8A8_UNorm,
            ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst, "Test.LandscapeControl"};
        Image.Texture = Device.CreateTexture(Image.Desc);
        EXPECT(Image.Texture.IsValid() && Device.UploadTextureBlocking(Image.Texture, std::as_bytes(std::span(Pixels))));
        Image.BindlessIndex = Device.RegisterBindlessTexture(Image.Texture, ERHISamplerType::LinearClamp);
        EXPECT(Image.BindlessIndex != KInvalidBindlessIndex);
    };
    constexpr FPixel R{255,0,0,0}, RG{255,255,0,0}, A{0,0,0,255};
    Control(First.Albedo, {R, RG, A, Clear});
    Control(Second.Albedo, {Clear, Clear, Clear, Clear});
    Control(Third.Albedo, {R, R, R, R});
    Control(Atlas.Albedo, {R, FPixel{0,255,0,0}, FPixel{0,0,255,0}, A});
    constexpr FAssetGuid FirstMap{50,1}, SecondMap{50,2};
    constexpr FAssetGuid PackedGround{50,3}, PackedLeft{50,4}, PackedRight{50,5};
    constexpr FAssetGuid LeftWindow{50,6}, RightWindow{50,7};
    std::string Error;
    const std::array ControlA{First.Albedo, Second.Albedo};
    const std::array ControlB{Second.Albedo, Third.Albedo};
    auto Invalid = ControlA;
    Invalid[0].Desc.Format = ERHIFormat::R8_UNorm;
    EXPECT(!MakeLandscapeSurface(*Program, {Ground, FirstMap}, Left, Invalid, Error));
    Invalid[0].Desc.Format = ERHIFormat::R8G8B8A8_SRGB;
    EXPECT(!MakeLandscapeSurface(*Program, {Ground, FirstMap}, Left, Invalid, Error));
    EXPECT(!MakeLandscapeSurface(*Program, {Ground, FirstMap}, Left, {}, Error));
    auto L = MakeLandscapeSurface(*Program, {Ground, FirstMap}, Left, ControlA, Error);
    auto Rhs = MakeLandscapeSurface(*Program, {Ground, SecondMap}, Right, ControlB, Error);
    EXPECT(L && Rhs && Error.empty());
    EXPECT(!L->Bind("TerrainWeight0", Invalid[0]));
    auto Tampered = *L;
    Tampered.Samples[Program->Controls[0].TextureSlot] = Invalid[0];
    EXPECT(!LandscapeDetail::ValidPaint(Tampered));
    Tampered = {};
    Tampered.Landscape = L->Landscape;
    EXPECT(!LandscapeDetail::ValidPaint(Tampered));
    const std::array Atlases{Atlas.Albedo, First.Albedo};
    auto PL = MakeLandscapeSurface(*Packed, {PackedGround, LeftWindow}, PackedLeft, Atlases, Error);
    auto PR = MakeLandscapeSurface(*Packed, {PackedGround, RightWindow}, PackedRight, Atlases, Error);
    EXPECT(PL && PR);
    EXPECT(PL->Bind("PaintWindow", *Start.ScaleBias(4,1)) && PL->Bind("MaskWindow", *End.ScaleBias(4,1)));
    EXPECT(PR->Bind("PaintWindow", *End.ScaleBias(4,1)) && PR->Bind("MaskWindow", *Start.ScaleBias(4,1)));
    std::vector<FSurface> Surfaces;
    for (auto* S : {&*L, &*Rhs, &*PL, &*PR})
    {
        S->Model = ESurfaceModel::Unlit;
        EXPECT(S->Bind("Tint", FShaderFloat4{1,0,0,0}));
        EXPECT(S->Bind("DebugORM", FShaderFloat4{}));
        EXPECT(S->Bind("DetailMap", Owned.Albedo));
        Surfaces.push_back(std::move(*S));
    }
    const auto Bindings = CollectLandscapeBindings(Surfaces);
    Geometry.emplace(std::move(Surfaces));
    Owned.Attach(*Geometry, Counts);
    WaitForPrograms(*Geometry, *Renderer.GetMaterial());

    const FHeightSource Grid{Height, 2, 2, 0, 0, {2.f, 2.f}, 0.f, .5f, {}};
    const std::array Ids{Left, Right, PackedLeft, PackedRight};
    auto Backend = CreateBackend();
    const auto Build = [&](FAssetGuid Map)
    {
        FRenderProxy P;
        P.Object = 1;
        P.Payload = FLandscapeProxy{Height, Ground, Map, 1, 1};
        P.RelativePosition = {-1,-1,0};
        P.RelativeWorldAabb = {{-1,-1,0},{1,1,1}};
        P.VisibilityMask = Landscape;
        auto Result = Backend->Build({Publish({&P,1}), {}, {}, {}, {&Grid,1}, Ids, {}, Bindings}, Error);
        EXPECT(Result && Result->Candidates.size() == 1 && Result->Batches.size() == 1);
        return Result;
    };
    const auto TileA = Build(FirstMap), TileB = Build(SecondMap);
    auto& View = Run.View;
    View = {};
    View.Heights = {&Owned.HeightImage, 1};
    FVisibility Visibility;
    const auto Draw = [&](const std::shared_ptr<const FScene>& Scene, bool Resolve)
    {
        View.Scene = Scene;
        View.Visibility = Resolve ? &Visibility : nullptr;
        const auto G = Run.Enqueue(Landscape, 1, 0);
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus() == ERDGSubmitStatus::Accepted);
        EXPECT(!Counts.HasVisibility); // Only opaque rigid geometry produces a visibility ID buffer.
        Run.Read(G.Slot);
        Counts.Check(Device, *Scene, {0,0,0,1});
    };
    const auto Near = [&](unsigned X, FPixel Color)
    {
        const auto Start = (Side / 2 * Side + X) * sizeof(FPixel);
        for (unsigned I = 0; I < 4; ++I)
        {
            const auto Got = std::to_integer<int>(Run.Pixels[Start + I]);
            if (std::abs(Got - Color[I]) > 2)
                std::fprintf(stderr, "landscape x=%u channel=%u got=%d expected=%u\n", X, I, Got, unsigned(Color[I]));
            EXPECT(std::abs(Got - Color[I]) <= 2);
        }
    };
    Draw(TileA, false);
    Near(0, Red);
    Near(47, {129,126,0,255});
    Near(80, Cyan);
    Near(127, Blue);
    const auto Original = Run.Pixels;
    Draw(TileA, true);
    EXPECT(Run.Pixels == Original);
    Draw(TileB, false);
    Near(0, Yellow);
    Near(127, Yellow);
    EXPECT(Geometry->SetSurfaceValue(Left, "DebugORM", {1,0,0,0}));
    Draw(TileA, true);
    Near(0, Green);
    Near(47, {126,129,0,255});
    EXPECT(Geometry->SetSurfaceValue(Left, "DebugORM", {}));
    Draw(TileA, false);
    EXPECT(Run.Pixels == Original);
    using Clock = std::chrono::steady_clock;
    std::array<double, 21> AcceptedUs;
    for (auto& Us : AcceptedUs)
    {
        const auto Begin = Clock::now();
        const auto G = Run.Enqueue(Landscape, 1, 0);
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus() == ERDGSubmitStatus::Accepted);
        Us = std::chrono::duration<double, std::micro>(Clock::now() - Begin).count();
        Run.Read(G.Slot);
        Counts.Check(Device, *TileA, {0,0,0,1});
        EXPECT(!Counts.DeviceCopyBytes && !Counts.ResidentBuffersCreated && Run.Pixels == Original);
    }
    std::sort(AcceptedUs.begin(), AcceptedUs.end());

    // Two adjacent tiles share one authoring program and height atlas.
    // Reversing submission order must not swap the selected brush maps.
    auto Half = Grid;
    Half.Spacing = {1, 2};
    std::array<FRenderProxy, 2> Pair{};
    for (unsigned I = 0; I < 2; ++I)
    {
        auto& P = Pair[I];
        P.Object = 1 + I;
        P.Payload = FLandscapeProxy{Height, Ground, I ? SecondMap : FirstMap, 1, 1};
        const float X = static_cast<float>(I) - 1;
        P.RelativePosition = {X,-1,0};
        P.RelativeWorldAabb = {{X,-1,0},{X+1,1,1}};
        P.VisibilityMask = Landscape;
    }
    for (bool Resolve : {false, true})
    {
        View.Scene = Backend->Build({Publish(Pair), {}, {}, {}, {&Half,1}, Ids, {}, Bindings}, Error);
        EXPECT(View.Scene && View.Scene->Batches.size() == 2);
        View.Visibility = Resolve ? &Visibility : nullptr;
        const auto G = Run.Enqueue(Landscape, 1, 0);
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus() == ERDGSubmitStatus::Accepted);
        Run.Read(G.Slot);
        Near(0, Red);
        Near(63, Blue);
        Near(64, Yellow);
        Near(127, Yellow);
        std::swap(Pair[0], Pair[1]);
    }
    // Without a per-image window, x=63 reads A instead of G and both tiles
    // repeat the whole atlas. Check every centre in each half, including
    // the two pixels on either side of the seam.
    Pair[0].Payload = FLandscapeProxy{Height, PackedGround, LeftWindow, 1, 1};
    Pair[1].Payload = FLandscapeProxy{Height, PackedGround, RightWindow, 1, 1};
    const auto CheckPacked = [&](bool Resolve, bool Single)
    {
        View.Visibility = Resolve ? &Visibility : nullptr;
        const auto G = Run.Enqueue(Landscape, 1, 0);
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus() == ERDGSubmitStatus::Accepted);
        EXPECT(!Counts.HasVisibility);
        Run.Read(G.Slot);
        for (unsigned X = 0; X < Side/2; ++X)
        {
            const auto GreenByte = static_cast<std::uint8_t>((2*X + 1)*255 / Side);
            Near(X, Single ? Red : FPixel{static_cast<std::uint8_t>(255 - GreenByte), GreenByte, 0, 255});
            // Second control contributes yellow, with equal weight.
            Near(X + Side/2, {128, static_cast<std::uint8_t>((255 + GreenByte)/2), 128, 255});
        }
    };
    for (bool Resolve : {false, true})
    {
        View.Scene = Backend->Build({Publish(Pair), {}, {}, {}, {&Half,1}, Ids, {}, Bindings}, Error);
        EXPECT(View.Scene && View.Scene->Batches.size() == 2);
        CheckPacked(Resolve, false);
        std::swap(Pair[0], Pair[1]);
    }
    // Retarget only the left tile's first control without republishing
    // geometry. A one-texel window has zero gradients on both axes.
    const auto [SX, SY, BX, BY] = *Point.ScaleBias(4,1);
    EXPECT(Geometry->SetSurfaceValue(PackedLeft, "PaintWindow", {SX, SY, BX, BY}));
    CheckPacked(false, true);
    CheckPacked(true, true);
    View = {};
    EXPECT(Owned.Release());
    std::printf("Landscape 5 layers, 2 control maps, 2 whole + 2 atlas rows, 1 draw per tile, "
                "opposite packing and single-texel update verified, direct terrain, "
                "stable geometry copies=0, warm CPU to acceptance p50/p95 %.1f/%.1f us\n",
                AcceptedUs[10], AcceptedUs[19]);
}
