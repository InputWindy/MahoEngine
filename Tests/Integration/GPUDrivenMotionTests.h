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

void TestMotion(FRun& Run)
{
    TestSurfaceBake();
    using FVelocityGeometry = TGeometryRenderFeature<TGeometryTraits<Translucency::FAlphaTraits, true, true>>;
    static_assert(FVelocityGeometry::FFeatureTraits::Requirements.MinColorAttachments == 4);
    static_assert(FGeometry::FFeatureTraits::Requirements.MinColorAttachments == 3);
    struct FProjection final : IRenderFeature
    {
        bool Stale = true, Reversed = false;
        std::string_view GetName() const noexcept override { return "Test.Projection"; }
        std::int32_t GetOrder() const noexcept override { return -5; }
        void OnRecord(const FRenderFrameContext& Ctx) override
        {
            auto& Projection = Ctx.Blackboard->Emplace<FTemporalViews>().Main;
            Projection.RasterViewProjection = Ctx.Blackboard->Find<FView>()->ViewProjection;
            Projection.StableViewProjection = Projection.PreviousViewProjection = FVertexObjectData::Identity;
            Projection.PreviousViewProjection[13] = Reversed ? .125f : -.125f;
            Projection.JitterUV = {.5f/Side,0};
            Projection.HasHistory = true;
            Projection.GraphId = Ctx.Builder.GetGraphId() + unsigned(Stale);
        }
    } Projection;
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
