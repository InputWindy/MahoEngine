// Copyright (c) 2026 Maho Engine contributors.
#pragma once
void TestSurfaceBake()
{
    FMeshAssetMeta Meta{};
    Meta.MaterialSlots = {{"Left",Left},{"Right",Right}};
    Meta.Lods = {{0,4,6,0,1,{{0,3,0},{3,3,1}}}};
    std::array Levels{MakeMesh<FStaticMeshLodPayload>(false)};
    const auto Modify = [](unsigned, unsigned Slot, auto& Vertex)
    {
        Vertex.Position[2] = float(Slot);
        Vertex.UV0[1] = 1.f - float(Slot);
        return true;
    };
    const auto Out = BakeSurfaceVertices<FStaticMeshLodPayload>(Meta, Levels, Modify);
    EXPECT(Out && Out->Meta.Lods[0].VertexCount == 6 && Out->Meta.BoundsMax[2] == 1.f);
    const auto& MeshData = Out->Levels.front();
    const auto& First = MeshData.Vertices[MeshData.Indices[0]];
    const auto& Second = MeshData.Vertices[MeshData.Indices[3]];
    EXPECT(First.Position[2]==0 && Second.Position[2]==1 && Second.UV0[1]==0);
    EXPECT(Levels[0].Vertices.size()==4 && Levels[0].Vertices[0].Position[2]==0);
    EXPECT(!BakeSurfaceVertices<FStaticMeshLodPayload>(Meta,Levels,
        [](unsigned, unsigned Slot, auto&){ return Slot==0; }));
    Levels[0].Indices[5] = UINT32_MAX;
    EXPECT(!BakeSurfaceVertices<FStaticMeshLodPayload>(Meta,Levels,Modify));
    Meta.bIsSkinned = true;
    Meta.SkeletonGuid = Skeleton;
    std::array SkinLevels{MakeMesh<FSkinnedMeshLodPayload>(false)};
    const auto Skin = BakeSurfaceVertices<FSkinnedMeshLodPayload>(Meta,SkinLevels,Modify);
    EXPECT(Skin && Skin->Levels[0].Vertices.back().BoneWeights[0]==65535);
    EXPECT(!BakeSurfaceVertices<FSkinnedMeshLodPayload>(Meta,SkinLevels,
        [](unsigned, unsigned, auto& V){ V.BoneIndices[0]=5; return true; }));
    EXPECT(!BakeSurfaceVertices<FSkinnedMeshLodPayload>(Meta,SkinLevels,
        [](unsigned, unsigned, auto& V){ V.Tangent[3]=0; return true; }));
    EXPECT(!BakeSurfaceVertices<FSkinnedMeshLodPayload>(Meta,SkinLevels,
        [](unsigned, unsigned, auto& V){ std::ranges::copy(V.Normal,V.Tangent); return true; }));
    std::ranges::fill(SkinLevels[0].Vertices[0].BoneWeights,std::uint16_t{});
    EXPECT(!BakeSurfaceVertices<FSkinnedMeshLodPayload>(Meta,SkinLevels,Modify));
    const std::array<FSurfaceTexel,1> Source{FSurfaceTexel{1,2,3,255}};
    EXPECT(!BakeSurfaceCoverage(1,1,Source,[](float,float,const auto&){return NAN;}));
    EXPECT(!BakeSurfaceCoverage(UINT32_MAX,UINT32_MAX,Source,[](float,float,const auto&){return 1.f;}));
}

struct FTestProjection final : IRenderFeature
{
    bool Stale = true, Reversed = false, StaticCamera = false;
    std::string_view GetName() const noexcept override { return "Test.Projection"; }
    std::int32_t GetOrder() const noexcept override { return -5; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& Projection = Ctx.Blackboard->Emplace<FTemporalViews>().Main;
        Projection.RasterViewProjection = Ctx.Blackboard->Find<FView>()->ViewProjection;
        Projection.StableViewProjection = Projection.PreviousViewProjection = FVertexObjectData::Identity;
        if (!StaticCamera) Projection.PreviousViewProjection[13] = Reversed ? .125f : -.125f;
        if (!StaticCamera) Projection.JitterUV = {.5f/Side,0};
        Projection.HasHistory = true;
        Projection.GraphId = Ctx.Builder.GetGraphId() + unsigned(Stale);
    }
};

void TestMotion(FRun& Run)
{
    TestSurfaceBake();
    using FVelocityGeometry = TGeometryRenderFeature<TGeometryTraits<Translucency::FAlphaTraits, true, true>>;
    static_assert(FVelocityGeometry::FFeatureTraits::Requirements.MinColorAttachments == 4);
    static_assert(FGeometry::FFeatureTraits::Requirements.MinColorAttachments == 3);
    FTestProjection Projection;
    auto& Host = Run.Assets;
    auto& Renderer = Host.Renderer;
    std::vector<FSurface> Surfaces;
    for (const auto Id : Materials) Surfaces.push_back(FSurface{Id});
    FVelocityGeometry Geometry(std::move(Surfaces));
    auto Limited = Renderer.GetResolvedCaps();
    Limited.Raw.MaxUniformBufferRange = 127;
    EXPECT(!CheckRenderRequirements(Geometry.GetRequirements(),Limited));
    FCountProbe Counts;
    Counts.ExpectMotion = true;
    FAssets Owned{Host.Device,Renderer};
    FRun::FScopedObserver Observer(Run,Geometry);
    Owned.Attach(Geometry,Counts);
    WaitForPrograms(Geometry,*Renderer.GetMaterial());
    EXPECT(Renderer.AttachExternalFeature(&Projection));
    struct FCleanup
    {
        FRenderer& Renderer;
        IRenderFeature& Pass;
        ~FCleanup() { (void)Renderer.DetachExternalFeature(&Pass); }
    } Cleanup{Renderer,Projection};
    Run.View = {};
    Run.View.Scene = BuildScene(EScene::All,true);
    Run.View.Heights = {&Host.HeightImage,1};
    Run.Tasks.Advance(Run.Tasks.Frame()+1);
    EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}));
    Projection.Stale = false;
    FVisibility Visibility{};
    // Change sign in the second graph. Reusing stale readback bytes must fail.
    for (unsigned Step = 0; Step < 3; ++Step)
    {
        const bool Resolve = Step != 0;
        Projection.Reversed = Step == 1;
        Run.View.Visibility = Resolve ? &Visibility : nullptr;
        const auto G = Run.Enqueue(Static,1,1.f/Side);
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
        // Submission acceptance is not device completion. The synchronous
        // graphics capture retires the preceding velocity transfer as well.
        Run.Read(G.Slot);
        Run.Pixel(-.18f, {255,255,255,255});
        Run.Pixel(0.f, Clear); // the baked gap survives both raster paths
        const auto Pixel = Counts.ReadCaptures(Host.Device)[0];
        // (+1/8, +/-1/16, 1/2, 1). Separate world interpolants can
        // straddle one binary16 rounding boundary. The half-pixel
        // jitter is 32+ times larger than this permitted one-ULP error.
        std::printf("GPUDriven velocity resolve=%d half=%x,%x,%x,%x\n",int(Resolve),Pixel[0],Pixel[1],Pixel[2],Pixel[3]);
        EXPECT(std::abs(int(Pixel[0])-0x3000)<=1 && std::abs(int(Pixel[1])-(Projection.Reversed ? 0x2c00 : 0xac00))<=1);
        EXPECT(std::abs(int(Pixel[2])-0x3800)<=1 && Pixel[3]==0x3c00);
    }
    Run.View = {};
    EXPECT(Owned.Release());
}

// Material motion alone, with a stationary camera and no object history.
// Compare every sample, including uncovered pixels, to an analytic silhouette.
void TestAnimatedSurface(FRun& Run)
{
    auto& Host=Run.Assets;
    auto& Renderer=Host.Renderer;
    auto& Device=Host.Device;
    FAssets TextureOwner{Device,Renderer};
    TextureOwner.Albedo.Desc={1,1,1,ERHIFormat::R8G8B8A8_UNorm,
        ERHITextureUsage::Sampled|ERHITextureUsage::TransferDst,"Test.Detail"};
    auto& Detail=TextureOwner.Albedo;
    Detail.Texture=Device.CreateTexture(Detail.Desc);
    EXPECT(Detail.Texture.IsValid() && Device.UploadTextureBlocking(Detail.Texture,std::as_bytes(std::span(Red))));
    Detail.BindlessIndex=Device.RegisterBindlessTexture(Detail.Texture);
    EXPECT(Detail.BindlessIndex!=KInvalidBindlessIndex);
    std::vector<FSurface> Surfaces;
    for (const auto Id:Materials) Surfaces.push_back(FSurface{Id});
    auto& L=Surfaces[0];
    auto& R=Surfaces[1];
    L.Program.Body=R"glsl(
        vec3 a = SampleMaterial0(uv,dx,dy).rgb;
        vec3 b = SampleMaterial1(mp.UV1,mp.UV1Dx,mp.UV1Dy).rgb;
        surf.BaseColor = vec3(b.r,0.0,a.b);
    )glsl";
    L.Program.TextureCount=2;
    L.Samples={Host.Albedo,Detail};
    R.Color={0,1,0,1};
    R.Blend=ESurfaceBlend::Masked;
    L.Program.Silhouette.MaxDisplacement=R.Program.Silhouette.MaxDisplacement=.125f;
    L.Program.Silhouette.WorldPositionOffset=R.Program.Silhouette.WorldPositionOffset="offset.x=0.125*time;";
    // Raw UV.x spans [-1,1]. At t=1 only its last quarter remains.
    // At t=.5 the other three quarters hit the exact coverage threshold.
    R.Program.Silhouette.Coverage=R"glsl(
        if (floatBitsToUint(time)==0x80000000u) alpha=0.0;
        else alpha *= 1.0-time*(1.0-step(0.5,uv0.x));
    )glsl";
    auto Invalid=L.Program;
    Invalid.TextureCount=1;
    EXPECT(!Invalid.IsValid());
    Invalid=L.Program;
    Invalid.Body="surf.BaseColor=texture(Albedo,uv).rgb;";
    EXPECT(!Invalid.IsValid());
    Invalid=L.Program;
    Invalid.Silhouette.MaxDisplacement=NAN;
    EXPECT(!Invalid.IsValid());

    TGeometryRenderFeature<TGeometryTraits<Translucency::FAlphaTraits,true,true>> Geometry(std::move(Surfaces));
    FCountProbe Counts;
    Counts.ExpectMotion=Counts.FullMotion=true;
    FTestProjection Projection;
    Projection.Stale=false;
    Projection.StaticCamera=true;
    FDepthViews Depth;
    Depth.Mode=FDepthViews::ECase::Whole;
    Depth.LightMain=false;
    FReadDepthAtlas Reader;
    FAssets Owned{Device,Renderer};
    FRun::FScopedObserver Observer(Run,Geometry);
    Owned.Attach(Geometry,Counts);
    WaitForPrograms(Geometry,*Renderer.GetMaterial());
    struct FScopedFeature
    {
        FRenderer& Renderer;
        IRenderFeature& Feature;
        FScopedFeature(FRenderer& R,IRenderFeature& F):Renderer(R),Feature(F) { EXPECT(R.AttachExternalFeature(&F)); }
        ~FScopedFeature() { (void)Renderer.DetachExternalFeature(&Feature); }
    } A(Renderer,Projection), B(Renderer,Depth), C(Renderer,Reader);
    Run.View={};
    auto& View=Run.View;
    View.Heights={&Host.HeightImage,1};
    View.VisibilityMask=Static;
    const auto Reject=[&]
    {
        Run.Tasks.Advance(Run.Tasks.Frame()+1);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&View}));
    };
    View.Scene=BuildScene(EScene::All);
    Reject();
    std::array Bounds{.125f,.0625f,0.f,0.f,0.f};
    View.Scene=BuildScene(EScene::All,false,Bounds);
    Reject();
    Bounds[1]=.125f;
    View.Scene=BuildScene(EScene::All,false,Bounds);
    View.PreviousMaterialTime=NAN;
    Reject();
    View.PreviousMaterialTime=0;
    View.MaterialTime=INFINITY;
    Reject();
    View.MaterialTime=0;
    Depth.FlipTime=true;
    Reject();
    Depth.FlipTime=false;
    FVisibility Vis;
    const unsigned Paths=Renderer.GetResolvedCaps().Raw.bShaderBufferInt64Atomics ? 4u : 3u;
    for (unsigned Path=0;Path<Paths;++Path)
    {
        Vis.bShadeBinning=Path==2;
        Vis.SoftwareExtent=Path==3 ? 64u : 0u;
        View.Visibility=Path ? &Vis : nullptr;
        std::vector<float> Depths(Side*Side);
        float Previous=0;
        for (const float Time : {0.f,1.f,.5f,.5f,0.f,-0.f,0.f})
        {
            View.MaterialTime=Time;
            View.PreviousMaterialTime=Previous;
            const auto G=Run.Enqueue(Static,1,0);
            EXPECT(Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
            Run.Read(G.Slot);
            const auto Motion=Counts.ReadVelocity(Device);
            EXPECT(Device.ReadbackBuffer(Reader.Buffer,std::as_writable_bytes(std::span(Depths))));
            for (unsigned K=0;K<Side*Side;++K)
            {
                const float X=(2.f*(K%Side)+1.f)/Side-1.f-.125f*Time;
                const float Y=(2.f*(K/Side)+1.f)/Side-1.f;
                const bool Inside=std::abs(X)<.36f && std::abs(Y)<.4f && (X<0 || (!std::signbit(Time) && (X>.27f || Time<=.5f)));
                const bool InvalidHistory=Inside && X>0 && ((X<.27f && Previous>.5f) || std::signbit(Previous));
                const FPixel Expected=Inside ? (X<0 ? FPixel{255,0,255,255} : Green) : Clear;
                FPixel Actual{};
                std::memcpy(Actual.data(),Run.Pixels.data()+K*4,4);
                const auto& M=Motion[K];
                const float Delta=Previous-Time;
                const int DX=Delta==0.f ? 0 : (Delta<0 ? 0x8000 : 0)+(std::abs(Delta)==1.f ? 0x2c00 : 0x2800);
                const bool CorrectVelocity=InvalidHistory ? M[3]==0xbc00
                    : !Inside ? M==FCountProbe::FHalfPixel{}
                    : M[3]==0x3c00 && std::abs(int(M[2])-0x3800)<=1 && (M[1]&0x7fff)<=1
                      && (DX ? std::abs(int(M[0])-DX)<=1 : (M[0]&0x7fff)<=1);
                if (Actual!=Expected || std::abs(Depths[K]-(Inside ? .5f : 0.f))>1.e-5f || !CorrectVelocity)
                {
                    std::fprintf(stderr,"Material path=%u time=%g->%g at %u,%u inside=%d color=%u,%u,%u,%u depth=%g motion=%x,%x,%x,%x\n",
                        Path,Previous,Time,K%Side,K/Side,int(Inside),Actual[0],Actual[1],Actual[2],Actual[3],Depths[K],M[0],M[1],M[2],M[3]);
                    EXPECT(false);
                }
            }
            Previous=Time;
        }
    }
    std::printf("GPUDriven animated surface verified paths=%u pixels=%u\n",Paths,Paths*7*Side*Side);
    Run.View={};
    EXPECT(Owned.Release());
}
