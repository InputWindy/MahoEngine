// Copyright (c) 2026 Maho Engine contributors.
#pragma once

void TestMaterialVaryings(FRun& Run)
{
    using E = EMaterialInput;
    FMaterialSource Source{.Name="Island.VertexProgram"};
    Source.Inputs = {{"Coordinates",E::UV,37},{"Scale",E::Float},{"Image",E::Texture2D},{"Unused",E::Color,9}};
    Source.Varyings = {
        {"Tex",E::Float2,"GetUV(Coordinates)*vec2(GetValue(Scale),1.)"},
        {"Shape",E::Float,"world.x*world.x"},
        {"Facing",E::Float,"normal.z"},
        {"Swatch",E::Float3,"SampleLevel(Image,uv0,0.).rgb"},
        {"Weight",E::Float,"time"},
        {"Dead",E::Float4,"GetColor(Unused)"}};
    // A post-interpolation evaluation would yield x*x, not the piecewise
    // linear .36*abs(x). Clip W varies horizontally in the perspective case.
    // Validate both terms of the quotient rule against the analytic slopes.
    Source.Surface = R"glsl(
        vec2 coord = GetVarying(Tex), gx = GetVaryingDx(Tex), gy = GetVaryingDy(Tex);
        float shape = GetVarying(Shape);
        float h = 1. + GetVarying(Weight) * mp.WorldPos.x;
        vec3 color = SampleGrad(Image,coord,gx,gy).rgb * GetVarying(Swatch);
        bool ok = abs(gx.x - 2.*h*h/(64.*.36)) < .003 && abs(gy.y - h/(64.*.8)) < .001
            && abs(gy.x) < .0005 && abs(gx.y - GetVarying(Weight)*mp.WorldPos.y*h/(64.*.8)) < .001
            && abs(abs(GetVaryingDx(Shape)) - .36*h*h/64.) < .0003
            && abs(abs(shape)-.36*abs(mp.WorldPos.x)) < .0002 && GetVarying(Facing)>.99;
        surf.BaseColor = ok ? (shape>0. ? color : color.bgr) : vec3(1,0,0);
    )glsl";
    FMaterialSourceError Error;
    const auto A = CompileMaterialSurface(Source,Error);
    EXPECT(A && A->IsValid() && A->Varyings.size()==5 && A->Inputs().VaryingPacks==2);
    EXPECT(A->Find("Scale") && A->Find("Scale")->Vertex && A->Find("Scale")->IsEditable()
        && !A->Find("Scale")->Surface && !A->Find("Unused") && !A->Inputs().Colors);
    EXPECT(A->Find("Image") && A->Find("Image")->Vertex && A->Find("Image")->Surface);
    FMaterialVertexUsage Channels;
    Channels.Include(*A);
    EXPECT(Channels.IsValid() && Channels.Channels(FMaterialVertexUsage::EStage::Surface).UVs.empty()
        && Channels.Channels(FMaterialVertexUsage::EStage::Vertex).UVs==std::vector<std::uint32_t>{37});
    auto Broken = *A;
    Broken.Varyings.clear();
    EXPECT(!Broken.IsValid());
    Broken = *A;
    Broken.Bindings.front().Vertex = !Broken.Bindings.front().Vertex;
    EXPECT(!Broken.IsValid());
    for (const auto Code : {"GetVarying(Shape)", "GetUVDx(Coordinates)", "GetValue(Unknown)",
                            "SampleGrad(Image,uv0,uv0,uv0)", "GetPayload(Shape)"})
    {
        auto Bad = Source;
        Bad.Varyings[0].Expression = Code;
        EXPECT(!CompileMaterialSurface(Bad,Error) && Error.Stage=="Vertex");
    }
    auto Bad = Source;
    Bad.Varyings[0].Expression = "uv0; return";
    EXPECT(!CompileMaterialSurface(Bad,Error) && Error.Stage=="Declaration");
    Bad = Source;
    Bad.Varyings[0].Type = E::Texture2D;
    EXPECT(!CompileMaterialSurface(Bad,Error));
    Bad = Source;
    Bad.Varyings[0].Name = "Scale";
    EXPECT(!CompileMaterialSurface(Bad,Error));
    Bad = Source;
    Bad.Varyings.push_back(Bad.Varyings.front());
    EXPECT(!CompileMaterialSurface(Bad,Error));
    Bad = Source;
    Bad.Surface = "surf.BaseColor=GetVarying(Absent);";
    EXPECT(!CompileMaterialSurface(Bad,Error) && Error.Field=="Absent");
    Bad = Source;
    Bad.Coverage = "alpha=GetVarying(Shape);";
    EXPECT(!CompileMaterialSurface(Bad,Error) && Error.Stage=="Coverage");
    Source.Varyings[1].Expression = "-world.x*world.x";
    const auto B = CompileMaterialSurface(Source,Error);
    EXPECT(B && B->IsValid() && A->Body==B->Body && MaterialVaryingKey(*A)!=MaterialVaryingKey(*B));
    auto Renamed = *B;
    Renamed.Varyings[1].Name = "Alias";
    EXPECT(MaterialVaryingKey(*B)==MaterialVaryingKey(Renamed));

    // A third program has a different layout and no material inputs.
    Source.Varyings = {{"Tint",E::Float4,"vec4(GetUV(Coordinates),normal.z,1.)"}};
    Source.Surface = "surf.BaseColor=vec3(step(2.,GetVarying(Tint).x),GetVarying(Tint).zw);";
    const auto C = CompileMaterialSurface(Source,Error);
    EXPECT(C && C->IsValid() && C->Inputs().VaryingPacks==1 && !C->TextureCount && !C->Inputs().Values);

    FMeshAssetMeta Meta;
    Meta.BoundsMin[0]=-.36f; Meta.BoundsMax[0]=.36f;
    Meta.BoundsMin[1]=-.4f; Meta.BoundsMax[1]=.4f;
    Meta.BoundingRadius=.54f;
    Meta.MaterialSlots={{"Left",Left},{"Right",Right}};
    Meta.Lods={{0,8,12,0,1.f,{{0,6,0},{6,6,1}}}};
    const std::array Meshes{MakeMesh<FStaticMeshLodPayload>(true)};
    const std::array<FShaderFloat2,8> UV{{{0,0},{1,0},{1,1},{0,1},{0,0},{1,0},{1,1},{0,1}}};
    const std::array Streams{FVertexChannel::UV(37,UV)};
    const std::array<FMeshChannels,1> Extra{{{Streams}}};
    const std::array Sources{FMeshSource{Mesh,0,&Meta,Meshes,{},Extra}};
    std::array<FRenderProxy,2> Proxies;
    for (unsigned I=0; I<2; ++I)
    {
        auto& P = Proxies[I];
        auto Instance = FStaticMeshProxy{Mesh};
        if (I)
        {
            EXPECT(Instance.OverrideMaterials.SetMaterial(0,Override));
            EXPECT(Instance.OverrideMaterials.SetMaterial(1,Override));
        }
        P.Object = I+1;
        P.VisibilityMask = I ? Dynamic : Static;
        P.RelativePosition = {0,0,.5f};
        P.RelativeWorldAabb = {{-.36f,-.4f,.5f},{.36f,.4f,.5f}};
        P.Payload = Instance;
    }
    auto& Device = Run.Assets.Device;
    auto& Renderer = Run.Assets.Renderer;
    FAssets Images{Device,Renderer};
    Images.Upload();
    std::vector<FSurface> Surfaces;
    for (const auto Id : Materials)
    {
        auto& S = Surfaces.emplace_back();
        S.Material = Id;
        S.Model = ESurfaceModel::Unlit;
        if (Id==Override)
        {
            S.Blend = ESurfaceBlend::Translucent;
            S.Program = *C;
            continue;
        }
        if (Id==Coarse || Id==Ground) continue;
        S.Program = Id==Right ? *B : *A;
        EXPECT(S.Bind("Scale",FShaderFloat4{2,0,0,0}) && S.Bind("Image",Images.Albedo));
    }
    FGeometry Geometry(std::move(Surfaces));
    FCountProbe Counts;
    FAssets Owned{Device,Renderer};
    FRun::FScopedObserver Observer(Run,Geometry);
    Owned.Attach(Geometry,Counts);
    WaitForPrograms(Geometry,*Renderer.GetMaterial());
    std::string Diagnostic;
    auto& View = Run.View;
    View = {};
    const auto Backend = CreateBackend();
    EXPECT(Backend);
    View.Scene = Backend->Build({Publish(Proxies),Sources,{},{},{},Materials},Diagnostic);
    EXPECT(View.Scene);
    FVisibility Visibility{};
    const auto Draw = [&](unsigned Mask, bool Resolve, FPixel L, FPixel R)
    {
        View.Visibility = Resolve ? &Visibility : nullptr;
        const auto Job = Run.Enqueue(Mask,1,0);
        EXPECT(Renderer.WaitForSubmissions() && Job.GetStatus()==ERDGSubmitStatus::Accepted);
        Run.Read(Job.Slot);
        Run.Pixel(-.18f,L);
        Run.Pixel(.18f,R);
    };
    for (const float Perspective : {0.f, .5f})
    {
        View.MaterialTime = Perspective;
        View.ViewProjection[3] = Perspective;
        Draw(Static,false,Cyan,Yellow);
        Visibility.bShadeBinning = false;
        Draw(Static,true,Cyan,Yellow);
        Visibility.bShadeBinning = true;
        Draw(Static,true,Cyan,Yellow);
        Draw(Dynamic,false,Cyan,Cyan);
    }
    const auto Compiles = Renderer.GetMaterial()->GetStats().ShaderCompileCount;
    EXPECT(Geometry.SetSurfaceValue(Left,"Scale",{1,0,0,0}));
    Draw(Static,false,Red,Yellow);
    Draw(Static,true,Red,Yellow);
    EXPECT(Renderer.GetMaterial()->GetStats().ShaderCompileCount==Compiles && !Device.GetCounters().ValidationErrors);
    View = {};
    EXPECT(Owned.Release() && Images.Release());
    std::printf("GPUDriven typed vertex varyings, affine/perspective gradients, direct/resolve and alpha passed\n");
}
