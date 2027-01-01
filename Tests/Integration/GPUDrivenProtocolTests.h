// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// A 96-texel ramp spans 48 pixels. Two adjacent solid mips provide
// independent controls for halving and doubling the sampled gradients.
void UploadProtocolMips(FRun& Run, FSurfaceImage& Image)
{
    Image.Desc = {96,1,3,ERHIFormat::R8G8B8A8_UNorm,
        ERHITextureUsage::Sampled|ERHITextureUsage::TransferDst,"Test.Protocol"};
    Image.Texture = Run.Assets.Device.CreateTexture(Image.Desc);
    EXPECT(Image.Texture.IsValid());
    std::array<FPixel,96+48+24> Texels{};
    std::fill_n(Texels.begin(),96,Yellow);
    std::fill_n(Texels.begin()+96,24,FPixel{255,0,0,64});
    std::fill_n(Texels.begin()+120,24,Green);
    std::fill_n(Texels.begin()+144,24,Cyan);
    auto& Service=*Run.Assets.Renderer.GetRDG();
    const auto Frame=Run.Tasks.Frame()+1;
    EXPECT(Run.Tasks.Advance(Frame).Frame==Frame);
    FRDGBuilder Graph(Service);
    const auto Src=Graph.CreateTransientBuffer({sizeof(Texels),ERHIBufferUsage::TransferSrc,
        ERHIMemoryUsage::CpuToGpu,"Test.ProtocolPixels"},std::as_bytes(std::span(Texels)));
    const auto Dst=Graph.ImportExternalTexture("Test.Protocol",Image.Texture,Image.Desc,ERHITextureState::Undefined);
    EXPECT(Graph.AddPass("Test.UploadProtocolMips",[=](IRDGPassBuilder& P)->FRDGExecuteFn
    {
        if (!P.ReadBuffer(Src,ERHIBufferState::TransferSrc) || !P.WriteTexture(Dst,ERHITextureState::TransferDst)) return {};
        return [=](const FRDGPassContext& C)
        {
            const auto Data=C.GetRHIBuffer(Src);
            const auto Map=C.GetRHITexture(Dst);
            C.CommandList.CopyBufferToTexture(Data,Map,{.Extent={96,1,1}});
            C.CommandList.CopyBufferToTexture(Data,Map,{.MipLevel=1,.Extent={48,1,1}},96*sizeof(FPixel));
            C.CommandList.CopyBufferToTexture(Data,Map,{.MipLevel=2,.Extent={24,1,1}},144*sizeof(FPixel));
        };
    }));
    EXPECT(Graph.AddPass("Test.ProtocolReady",[=](IRDGPassBuilder& P)->FRDGExecuteFn
    {
        if (!P.ReadTexture(Dst)) return {};
        return [](const FRDGPassContext&) {};
    },ERDGPassFlags::NeverCull));
    const auto Job=Graph.Execute(Run.Tasks);
    EXPECT(Job && Service.WaitForSubmissions() && Job.GetStatus()==ERDGSubmitStatus::Accepted);
}

// Five independent factories must produce the same plane. A bone lifts
// the skin, a height bias lifts the tile, and time shifts all three in X.
// Verify final colour and a simultaneous shadow-depth capture against the
// analytic rectangle, including the half-alpha boundary and empty pixels.
void TestMaterialProtocol(FRun& Run)
{
    using E = EMaterialInput;
    FMaterialSource Source{.Name="Test.SharedSurface"};
    Source.Inputs = {{"Coordinates",E::UV,0},{"LodProbe",E::Texture2D},{"Unused",E::Data,31},{"Basis",E::Float4}};
    Source.Varyings = {{"PositionX",E::Float,"world.x"}};
    Source.WorldPositionOffset = "offset.x=.125*time;";
    Source.MaxDisplacement = .125f;
    Source.Surface = R"glsl(
        vec2 coord = GetUV(Coordinates);
        vec2 gx = GetUVDx(Coordinates), gy = GetUVDy(Coordinates);
        bool ok = abs(mp.Time-.5)<.0001 && abs(mp.WorldPos.z-.5)<.0001 && mp.WorldNormal.z>.999
            && length(mp.WorldTangent-GetValue(Basis))<.0001
            && abs(GetVarying(PositionX)-mp.WorldPos.x)<.0001
            && abs(2.*mp.ScreenUV.x-1.-mp.WorldPos.x)<.0001
            && length(mp.WorldPos.xy-(coord-.5)*.75-vec2(.0625,0))<.0001
            && length(gx-vec2(1./48.,0))<.0001 && length(abs(gy)-vec2(0,1./48.))<.0001
            && SampleGrad(LodProbe,coord,gx*.5,gy*.5).rgb==vec3(1,1,0)
            && SampleGrad(LodProbe,coord,gx*2.,gy*2.).rgb==vec3(0,1,1);
        if (!ok) surf.BaseColor=vec3(0,0,1);
    )glsl";
    FMaterialSourceError Error;
    const auto Program = CompileMaterialSurface(Source,Error);
    EXPECT(Program && Program->IsValid() && !Program->Find("Unused") && !Program->Inputs().Data);

    auto& Device = Run.Assets.Device;
    auto& Renderer = Run.Assets.Renderer;
    FAssets TextureOwner{Device,Renderer};
    auto& Image = TextureOwner.Albedo;
    UploadProtocolMips(Run,Image);
    Image.BindlessIndex = Device.RegisterBindlessTexture(Image.Texture,ERHISamplerType::NearestClamp);
    EXPECT(Image.BindlessIndex!=KInvalidBindlessIndex);
    constexpr std::array Ids{Left,Right,Override};
    constexpr std::array Modes{ESurfaceBlend::Opaque,ESurfaceBlend::Masked,ESurfaceBlend::Translucent};
    std::vector<FSurface> Surfaces;
    for (unsigned I=0; I<Modes.size(); ++I)
    {
        auto& S = Surfaces.emplace_back();
        S.Material = Ids[I];
        S.Blend = Modes[I];
        S.Program = *Program;
        S.Model = ESurfaceModel::Unlit;
        S.Albedo = Image;
        S.Color.W = .5f;
        EXPECT(S.Bind("LodProbe",Image));
        EXPECT(S.Bind("Basis",FShaderFloat4{1,0,0,1}));
    }
    FGeometry Geometry(std::move(Surfaces));
    FCountProbe Counts;
    FAssets Owned{Device,Renderer};
    Owned.Attach(Geometry,Counts);
    WaitForPrograms(Geometry,*Renderer.GetMaterial());
    FDepthViews Depth;
    Depth.Mode = FDepthViews::ECase::Whole;
    Depth.LightMain = false;
    FReadDepthAtlas Reader;
    struct FScopedStage
    {
        FRenderer& Owner;
        IRenderFeature& Stage;
        FScopedStage(FRenderer& R, IRenderFeature& F) : Owner(R), Stage(F) { EXPECT(R.AttachExternalFeature(&F)); }
        ~FScopedStage() { if (!Owner.DetachExternalFeature(&Stage)) Owner.Shutdown(); }
    } Capture(Renderer,Depth), Inspect(Renderer,Reader);

    FMeshAssetMeta Meta;
    Meta.BoundsMin[0]=Meta.BoundsMin[1]=-.375f;
    Meta.BoundsMax[0]=Meta.BoundsMax[1]=.375f;
    Meta.BoundingRadius=.54f;
    Meta.MaterialSlots={{"Surface",Left}};
    Meta.Lods={{0,4,6,0,1.f,{{0,6,0}}}};
    auto SkinMeta=Meta;
    SkinMeta.bIsSkinned=true;
    SkinMeta.SkeletonGuid=Skeleton;
    const auto Plane=[]<class T>(T MeshData)
    {
        for (auto& V : MeshData.Vertices)
            for (unsigned I=0;I<2;++I)
            {
                V.UV0[I]=V.Position[I]>0 ? 1.f : 0.f;
                V.Position[I]=(V.UV0[I]-.5f)*.75f;
            }
        return MeshData;
    };
    const std::array Rigid{Plane(MakeMesh<FStaticMeshLodPayload>(false))};
    const std::array Skins{Plane(MakeMesh<FSkinnedMeshLodPayload>(false))};
    const std::array Meshes{FMeshSource{Mesh,0,&Meta,Rigid,{}},FMeshSource{Skinned,0,&SkinMeta,{},Skins}};
    auto Bone=FVertexObjectData::Identity;
    Bone[14]=.25f;
    const FPoseSource Palette{Pose,9,Skeleton,{&Bone,1}};
    const FHeightSource Tile{Height,2,2,0,0,{.75f,.75f},0,.5f,{}};
    constexpr std::array Bounds{.125f,.125f,.125f};
    constexpr std::array Layers{Static,Skin,Landscape,Dynamic,Dynamic};
    GeneratedGeometry::FExpand Expand;
    Expand.Initialize(Renderer);
    const std::array<const IGeometryOperation*,1> Operations{&Expand};
    const auto Backend=CreateBackend();
    EXPECT(Backend);
    FVisibility Visibility;
    auto& View=Run.View;
    View={};
    View.MaterialTime=.5f;
    View.Heights={&Run.Assets.HeightImage,1};
    std::vector<float> Z(Side*Side);
    for (unsigned I=0; I<Modes.size(); ++I)
    {
        FStaticMeshProxy R{Mesh};
        FSkeletalMeshProxy S{Skinned};
        S.Pose=Pose;
        S.PoseRevision=Palette.Revision;
        EXPECT(R.OverrideMaterials.SetMaterial(0,Ids[I]) && S.OverrideMaterials.SetMaterial(0,Ids[I]));
        std::array<FRenderProxy,3> Objects{};
        Objects[0].Payload=R;
        Objects[0].RelativePosition.Z=.5f;
        Objects[1].Payload=S;
        Objects[1].RelativePosition.Z=.25f;
        Objects[2].Payload=FLandscapeProxy{Height,Ids[I],{},1,1};
        Objects[2].RelativePosition={-.375f,-.375f,0};
        for (unsigned J=0; J<Objects.size(); ++J)
        {
            Objects[J].Object=J+1;
            Objects[J].VisibilityMask=Layers[J];
            Objects[J].RelativeWorldAabb={{-.375f,-.375f,.5f},{.375f,.375f,.5f}};
        }
        std::string Diagnostic;
        View.Scene=Backend->Build({Publish(Objects),Meshes,{},{&Palette,1},{&Tile,1},Ids,Bounds},Diagnostic);
        if (!View.Scene) std::fprintf(stderr,"Material protocol build: %s\n",Diagnostic.c_str());
        EXPECT(View.Scene);
        const auto FixedScene=View.Scene;
        const auto GeneratedScene=GeneratedGeometry::Reserve(*Backend,Ids[I],Ids,Bounds);
        // A visibility request only exercises resolve on eligible geometry.
        for (bool Request : {false,true})
        for (unsigned J=0; J<Layers.size(); ++J)
        {
            const auto Layer=Layers[J];
            const bool Generated=Layer==Dynamic;
            const auto Before=Expand.Declarations;
            View.Scene=Generated ? GeneratedScene : FixedScene;
            View.Operations=std::span(Operations).first(Generated ? 1 : 0);
            if (Generated) Expand.Count=J-2;
            EXPECT(Geometry.SetSurfaceValue(Ids[I],"Basis",Generated ? FVec4{0,1,0,-1} : FVec4{1,0,0,1}));
            View.Visibility=Request ? &Visibility : nullptr;
            Reader.Visited=false;
            const auto Job=Run.Enqueue(Layer,1,0);
            EXPECT(Reader.Visited && Renderer.WaitForSubmissions() && Job.GetStatus()==ERDGSubmitStatus::Accepted);
            EXPECT(Expand.Declarations==Before+unsigned(Generated) && (Counts.GeneratedBytes!=0)==Generated);
            Run.Read(Job.Slot);
            EXPECT(Device.ReadbackBuffer(Reader.Buffer,std::as_writable_bytes(std::span(Z))));
            for (unsigned K=0; K<Side*Side; ++K)
            {
                const auto X=K%Side, Y=K/Side;
                const bool Inside=X>=44 && X<92 && Y>=40 && Y<88;
                const bool First=X<68;
                const bool Alpha=Modes[I]==ESurfaceBlend::Translucent;
                const bool Visible=Inside && !(First && Modes[I]==ESurfaceBlend::Masked);
                const float ExpectedDepth=Visible && !Alpha ? .5f : 0.f;
                const FPixel Expected=!Visible ? Clear : !Alpha ? (First ? Red : Green)
                    : First ? FPixel{32,0,0,32} : FPixel{0,128,0,128};
                for (unsigned C=0; C<4; ++C)
                {
                    const int Actual=std::to_integer<int>(Run.Pixels[4*K+C]);
                    if (std::abs(Actual-Expected[C])<=1 && std::abs(Z[K]-ExpectedDepth)<1.e-5f) continue;
                    std::fprintf(stderr,"Material protocol blend=%u layer=%u request=%d (%u,%u) channel=%u got=%d expected=%u depth=%g expected=%g\n",
                        I,unsigned(Layer),int(Request),X,Y,C,Actual,unsigned(Expected[C]),Z[K],ExpectedDepth);
                    EXPECT(false);
                }
            }
        }
    }
    View={};
    EXPECT(!Device.GetCounters().ValidationErrors);
    EXPECT(Expand.Declarations==12);
    std::printf("GPUDriven shared material verified rigid/skin/landscape/particle/ribbon x opaque/masked/alpha, 3 mips, colour and shadow depth pixels=%u\n",30*Side*Side);
}
