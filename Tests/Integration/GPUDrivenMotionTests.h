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
    bool Pair = false, SwapCaptures = false;
    std::array<FView,2> CaptureViews{};
    float PreviousOffset = 0;
    FRDGSubmissionTicket Last;
    std::uint64_t PreviousGraphId = 0;
    std::optional<std::uint64_t> OverrideGraphId;
    std::string_view GetName() const noexcept override { return "Test.Projection"; }
    std::int32_t GetOrder() const noexcept override { return -5; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& Views = Ctx.Blackboard->Emplace<FTemporalViews>();
        auto& Projection = Views.Main;
        Projection.RasterViewProjection = Ctx.Blackboard->Find<FView>()->ViewProjection;
        Projection.StableViewProjection = Projection.PreviousViewProjection = FVertexObjectData::Identity;
        Projection.PreviousViewProjection[12] = PreviousOffset;
        if (!StaticCamera) Projection.PreviousViewProjection[13] = Reversed ? .125f : -.125f;
        if (!StaticCamera) Projection.JitterUV = {.5f/Side,0};
        if (Last.GetStatus() == ERDGSubmitStatus::Accepted) PreviousGraphId = Last.GraphId;
        Last = Ctx.Builder.SubmissionTicket();
        Projection.HasHistory = PreviousGraphId != 0;
        Projection.PreviousGraphId = OverrideGraphId.value_or(PreviousGraphId);
        Projection.GraphId = Ctx.Builder.GetGraphId() + unsigned(Stale);
        if (Pair)
        {
            for (unsigned I=0; I<2; ++I)
            {
                const float Jitter = (I==unsigned(SwapCaptures) ? .375f : -.375f)/Side;
                auto& P = Views.Captures.emplace_back(Projection);
                if (!SwapCaptures)
                {
                    P.HasHistory = false;
                    P.PreviousGraphId = 0;
                    P.StableViewProjection[12] = .5f/Side;
                    P.JitterUV[0] = Jitter;
                    P.RasterViewProjection[12] = P.StableViewProjection[12] + 2*Jitter;
                }
                else
                {
                    P.PreviousViewProjection[12] = .5f/Side;
                    P.PreviousJitterUV[0] = Jitter;
                }
                CaptureViews[I] = *Ctx.Blackboard->Find<FView>();
                CaptureViews[I].ViewProjection = P.RasterViewProjection;
            }
            Ctx.Blackboard->Emplace<FCaptures>(FCaptures{CaptureViews});
        }
    }
};

// Compare every colour and velocity sample to a full import with the same
// accepted sequence. Only the incremental run sees a failed recording after
// host writes. That slot and the last accepted history then disagree.
void TestSparseTransforms(FRun& Run, FCountProbe& Probe, unsigned Count)
{
    const unsigned Changed = Count/3;
    FMeshAssetMeta Meta{};
    Meta.BoundsMin[0]=-.36f; Meta.BoundsMax[0]=.36f;
    Meta.BoundsMin[1]=-.4f; Meta.BoundsMax[1]=.4f;
    Meta.BoundingRadius=.54f;
    Meta.MaterialSlots={{"Left",Left}};
    Meta.Lods={{0,4,6,0,1.f,{{0,6,0}}}};
    std::array Levels{MakeMesh<FStaticMeshLodPayload>(false)};
    const FMeshSource Source{Mesh,0,&Meta,Levels,{}};
    const auto Backend = CreateBackend();
    auto& Renderer = Run.Assets.Renderer;
    const auto Slots = Renderer.GetRDG()->GetSlotCount();
    using FClock = std::chrono::steady_clock;
    using FUs = std::chrono::duration<double,std::micro>;
    std::vector<std::vector<FCountProbe::FHalfPixel>> Motion;
    std::vector<std::vector<std::byte>> Colors;
    for (const bool Sparse : {true,false})
    {
        FTestSceneStream World;
        std::vector<FMeshInstance> Items(Count);
        for (unsigned I = 0; I < Count; ++I)
        {
            Items[I].Identity = {Count-I,3}; // unrelated to the dense row
            Items[I].LocalTransform.Position.X = 4.;
        }
        Items.back().LocalTransform.Position.X = .5;
        FMeshInstanceStreamView Stream{InstanceStreamId,0,Items};
        FInstancedStaticMeshProxy Group{Mesh,{}, {InstanceStreamId,0,Count,0}, {}};
        FRenderProxy Proxy{};
        Proxy.Object = 7;
        Proxy.RelativePosition.Z = .5f;
        Proxy.RelativeWorldAabb = {{-2,-1,0},{5,1,1}};
        Proxy.VisibilityMask = Instances;
        auto& Target = Items[Changed];
        std::string Error;
        std::vector<double> Pack, Enqueue;
        std::uint64_t MaxBytes = 0, MaxRows = 0, MaxHistory = 0;
        const auto Publish = [&](double X)
        {
            Target.LocalTransform.Position.X = X;
            Group.Instances.Revision = ++Stream.Revision;
            Proxy.Payload = Group;
            const auto Scene = World.Publish({&Proxy,1});
            if (Sparse && Stream.Revision > 1)
            {
                const FMeshInstanceTransformChange Move{Proxy.Key(),Target.Identity,Target.LocalTransform};
                Run.View.Scene = Backend->UpdateTransforms(*Run.View.Scene,Scene,{&Move,1},Error);
            }
            else Run.View.Scene = Backend->Build({Scene,{&Source,1},{&Stream,1},{},{},Materials},Error);
            EXPECT(Run.View.Scene && Error.empty());
        };
        Run.View = {};
        // Reuse exactly one packet across all slots. Start in the default
        // shared mode, then opt in before the first edit. Only the writable
        // tables need a private allocation in the remaining slots.
        Publish(-.75);
        std::uint64_t WarmBytes = 0;
        for (const bool Reserve : {false,true})
        {
            Run.View.Residency.bReserveInstanceTables = Reserve;
            for (std::size_t I = 0; I < 3*Slots+1; ++I)
            {
                const auto G = Run.Enqueue(Instances,1,0);
                EXPECT(Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
                Run.Read(G.Slot);
                if (I>=2*Slots) EXPECT(!Probe.ResidentUploadBytes && !Probe.ResidentBuffersCreated);
                if (!Reserve) continue;
                EXPECT(!Probe.DeviceCopyBytes && !Probe.EncodedVertices && !Probe.CandidateRowsPlanned);
                if (Probe.ResidentUploadBytes)
                {
                    EXPECT(Probe.ResidentBuffersCreated==2);
                    EXPECT(Probe.ResidentUploadBytes==Count*(sizeof(FVertexObjectData)+sizeof(FCandidate)));
                }
                WarmBytes += Probe.ResidentUploadBytes;
            }
        }
        EXPECT(WarmBytes==(Slots-1)*Count*(sizeof(FVertexObjectData)+sizeof(FCandidate)));
        const auto Frames = 2*Slots+10;
        for (std::size_t I=0; I<Frames; ++I)
        {
            if (Sparse && I==2*Slots+2)
            {
                Publish(-1.25);
                Probe.Reject = FCountProbe::EReject::Recording;
                const auto Failed = Run.Enqueue(Instances,1,0);
                EXPECT(!Renderer.GetRDG()->WaitForSubmissions() && Failed.GetStatus()==ERDGSubmitStatus::Failed
                    && Failed.GetFailure().Stage==ERDGFailureStage::Recording);
                Probe.Reject = FCountProbe::EReject::None;
            }
            const auto Start = FClock::now();
            // Repeating the last pose must clear the previous motion row.
            const auto Step = std::min(I, Frames-2);
            Publish(-.625 + double(Step%9)/32.);
            const auto Packed = FClock::now();
            const auto Graph = Run.Enqueue(Instances,1,0);
            const auto Scheduled = FClock::now();
            EXPECT(Renderer.WaitForSubmissions() && Graph.GetStatus()==ERDGSubmitStatus::Accepted);
            Run.Read(Graph.Slot);
            Probe.Check(Run.Assets.Device,*Run.View.Scene,{2});
            const auto Pixels = Probe.ReadVelocity(Run.Assets.Device);
            if (Sparse)
            {
                Motion.push_back(Pixels);
                Colors.push_back(Run.Pixels);
            }
            else EXPECT(Motion[I]==Pixels && Colors[I]==Run.Pixels);
            if (I>2*Slots)
            {
                Pack.push_back(FUs(Packed-Start).count());
                Enqueue.push_back(FUs(Scheduled-Packed).count());
            }
            MaxBytes = std::max(MaxBytes, Probe.ResidentUploadBytes);
            MaxHistory = std::max(MaxHistory, Probe.HistoryRowsCompared);
            MaxRows = std::max(MaxRows, Probe.ObjectRowsCompared+Probe.CandidateRowsCompared);
            if (Sparse)
            {
                EXPECT(!Probe.CandidateRowsPlanned && !Probe.EncodedVertices && !Probe.DeviceCopyBytes);
                EXPECT(Probe.HistoryRowsCompared <= TSceneRows<FVertexObjectData>::PageSize);
                EXPECT(Probe.ObjectRowsCompared <= TSceneRows<FVertexObjectData>::PageSize);
                EXPECT(Probe.CandidateRowsCompared <= TSceneRows<FCandidate>::PageSize);
                EXPECT(Probe.ResidentUploadBytes <= sizeof(FVertexObjectData)+sizeof(FCandidate));
            }
            else EXPECT(Probe.CandidateRowsPlanned==Count);
            const auto& Sample = Pixels[Side*Side/2+Side/4];
            EXPECT(Sample[3]==0x3c00 && ((Sample[0]&0x7fff)<=1)==(I+1==Frames));
        }
        std::ranges::sort(Pack);
        std::ranges::sort(Enqueue);
        std::printf("gpu_driven_render mode=%s count=%u slots=%zu samples=%zu pack_p50_us=%.3f enqueue_p50_us=%.3f "
            "history_max=%llu slot_rows_max=%llu upload_max=%llu warm_private_bytes=%llu\n", Sparse?"delta":"full", Count,
            std::size_t(Slots), Pack.size(), Pack[Pack.size()/2], Enqueue[Enqueue.size()/2],
            static_cast<unsigned long long>(MaxHistory), static_cast<unsigned long long>(MaxRows),
            static_cast<unsigned long long>(MaxBytes), static_cast<unsigned long long>(WarmBytes));
    }
}

// Keep every object bit unchanged so only the operation's continuity key
// can invalidate an otherwise compatible object and camera history.
struct FMotionObjectCopyCS
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(SrcObjects)
        MAHO_WRITE_BUFFER(DstObjects)
        MAHO_SHADER_VALUE(std::uint32_t, Words)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i < Params.Words) DstObjects[i] = SrcObjects[i];
}
)glsl";
};

struct FMotionObjectCopy final : IGeometryOperation
{
    TCompiledShader<FMotionObjectCopyCS> Shader;
    std::uint64_t ExpectedPrevious = 0;
    EGeometryStream Outputs() const noexcept override { return EGeometryStream::Objects; }
    bool PreservesFixedObjects() const noexcept override { return true; }
    bool Record(const FRenderFrameContext& Ctx, const FGeometryStreams& In, const FGeometryStreams& Out) const override
    {
        if (In.PreviousGraphId != ExpectedPrevious || In.Objects == Out.Objects) return false;
        const auto Words = In.ObjectCount * std::uint32_t(sizeof(FVertexObjectData)/sizeof(std::uint32_t));
        const FMotionObjectCopyCS::FParameters P{In.Objects, Out.Objects, Words};
        return Ctx.Builder.AddPass("Test.MotionObjectCopy", Ctx.Pipelines.GetOrCreateComputePipeline(Shader),
            P, Dispatch2D({Words,1}));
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
    static_assert(FVelocityGeometry::FFeatureTraits::Requirements.MinUniformBufferRange == 144);
    Limited.Raw.MaxUniformBufferRange = 143;
    EXPECT(!CheckRenderRequirements(Geometry.GetRequirements(),Limited));
    FCountProbe Counts;
    Counts.ExpectMotion = true;
    FAssets Owned{Host.Device,Renderer};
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
    FTestSceneStream World;
    const auto Earlier = BuildScene(EScene::All,true,{},false,&World,.25f);
    const auto Current = BuildScene(EScene::All,true,{},false,&World);
    Run.View.Scene = Current;
    Run.View.Heights = {&Host.HeightImage,1};
    Run.Tasks.Advance(Run.Tasks.Frame()+1);
    EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}));
    Projection.Stale = false;
    FVisibility Visibility{};
    const auto Draw = [&](const auto& Scene)
    {
        Run.View.Scene = Scene;
        const auto G = Run.Enqueue(Static,1,1.f/Side);
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
        Run.Read(G.Slot);
        return G.GraphId;
    };
    // Change sign in the second graph. Reusing stale readback bytes must fail.
    for (unsigned Step = 0; Step < 3; ++Step)
    {
        const bool Resolve = Step != 0;
        Projection.Reversed = Step == 1;
        Run.View.Visibility = Resolve ? &Visibility : nullptr;
        Draw(Earlier);
        if (Step == 0)
        {
            // A later feature rejects the attempted step. Only the previous
            // accepted graph may contribute the next motion vector.
            Counts.Reject = FCountProbe::EReject::BeforeExecute;
            Run.View.Scene = Current;
            Run.Tasks.Advance(Run.Tasks.Frame()+1);
            EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}) && Counts.DidReject);
            Counts.Reject = FCountProbe::EReject::None;
        }
        if (Step == 1)
        {
            Counts.Reject = FCountProbe::EReject::Recording;
            Run.View.Scene = Current;
            const auto Failed = Run.Enqueue(Static,1,1.f/Side);
            EXPECT(!Renderer.GetRDG()->WaitForSubmissions() && Failed.GetStatus()==ERDGSubmitStatus::Failed
                && Failed.GetFailure().Stage==ERDGFailureStage::Recording);
            Counts.Reject = FCountProbe::EReject::None;
        }
        // Submission acceptance is not device completion. The synchronous
        // graphics capture retires the preceding velocity transfer as well.
        Draw(Current);
        Run.Pixel(-.18f, {255,255,255,255});
        Run.Pixel(0.f, Clear); // the baked gap survives both raster paths
        const auto Pixel = Counts.ReadCaptures(Host.Device)[0];
        // (+1/8, +/-1/16, 1/2, 1). Separate world interpolants can
        // straddle one binary16 rounding boundary. The half-pixel
        // jitter is 32+ times larger than this permitted one-ULP error.
        std::printf("GPUDriven velocity resolve=%d half=%x,%x,%x,%x\n",int(Resolve),Pixel[0],Pixel[1],Pixel[2],Pixel[3]);
        EXPECT(std::abs(int(Pixel[0])-0x3000)<=1 && std::abs(int(Pixel[1])-(Projection.Reversed ? 0x2c00 : 0xac00))<=1);
        EXPECT(std::abs(int(Pixel[2])-0x3800)<=1 && Pixel[3]==0x3c00);
        Draw(Current);
        const auto Still = Counts.ReadCaptures(Host.Device)[0];
        EXPECT((Still[0]&0x7fff)<=1 && Still[3]==0x3c00);
        // Re-entering an older view cannot pair its projection with a more
        // recent object pose, even if the current geometry did not change.
        for (const auto Unrelated : {1u,0u})
        {
            Projection.OverrideGraphId = Unrelated;
            Draw(Current);
            EXPECT(Counts.ReadCaptures(Host.Device)[0][3]==0xbc00);
        }
        Projection.OverrideGraphId.reset();
    }
    {
        FMotionObjectCopy Copy;
        std::string Error;
        Copy.Shader = Renderer.GetShaderCompiler()->Compile<FMotionObjectCopyCS>(Error);
        if (!Copy.Shader) std::fprintf(stderr, "Motion copy shader failed: %s\n", Error.c_str());
        EXPECT(Copy.Shader);
        const std::array<const IGeometryOperation*,1> Operations{&Copy};
        const auto Sample = [&] { return Counts.ReadCaptures(Host.Device)[0]; };
        Draw(Current);
        EXPECT(Sample()[3]==0x3c00);
        Run.View.Operations = Operations;
        Run.View.GeometryHistoryKey = 11;
        const auto Accepted = Draw(Earlier);
        EXPECT(Counts.GeneratedBytes && Sample()[3]==0xbc00);

        // A different key reached declaration but never replaced the accepted pose.
        Run.View.GeometryHistoryKey = 22;
        Run.View.Scene = Current;
        Counts.DidReject = false;
        Counts.Reject = FCountProbe::EReject::BeforeExecute;
        Run.Tasks.Advance(Run.Tasks.Frame()+1);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}) && Counts.DidReject);
        Counts.Reject = FCountProbe::EReject::None;
        Run.View.GeometryHistoryKey = 11;
        Copy.ExpectedPrevious = Accepted;
        Draw(Current);
        const auto Moved = Sample();
        EXPECT(std::abs(int(Moved[0])-0x3000)<=1 && Moved[3]==0x3c00);

        Copy.ExpectedPrevious = 0;
        Run.View.GeometryHistoryKey = 22;
        Draw(Current);
        EXPECT(Sample()[3]==0xbc00);
        Run.View.GeometryHistoryKey = 0;
        Run.View.Operations = {};
        Draw(Current);
        EXPECT(!Counts.GeneratedBytes && Sample()[3]==0xbc00);
        Draw(Current);
        EXPECT(Sample()[3]==0x3c00);
        Run.View.Operations = Operations;
        for (unsigned I=0; I<2; ++I)
        {
            Draw(Current);
            EXPECT(Sample()[3]==0xbc00); // Zero never establishes continuity.
        }
        Run.View.Operations = {};
    }
    Projection.StaticCamera = true;
    Counts.FullMotion = true;
    TestSparseTransforms(Run,Counts,10000);
    TestSparseTransforms(Run,Counts,100000);
    Run.View = {};
    EXPECT(Owned.Release());
}

void TestMaterialFrontend()
{
    using E = EMaterialInput;
    FMaterialSource Source{.Name="Grass"};
    Source.Inputs={{"UV",E::UV,37},{"Tint",E::Float3},{"Wind",E::Float},{"Mask",E::Texture2D},
        {"Inactive",E::Texture2D},{"Detail",E::Texture2D},{"Custom",E::Data,5},{"Layer",E::Payload,1}};
    Source.WorldPositionOffset="offset.x=GetValue(Wind)*SampleLevel(Mask,GetUV(UV),0.0).r;";
    Source.Coverage="alpha*=SampleLevel(Mask,GetUV(UV),0.0).a;";
    Source.Surface=R"glsl(
        // SampleGrad(Undefined,uv,dx,dy)
        surf.BaseColor*=GetValue(Tint)*SampleGrad(Detail,GetUV(UV),GetUVDx(UV),GetUVDy(UV)).rgb;
        SetPayload(Layer,GetData(Custom)); /* GetColor(NotAField) */
    )glsl";
    Source.MaxDisplacement=.25f;
    FMaterialSourceError Error;
    const auto Good=CompileMaterialSurface(Source,Error);
    EXPECT(Good && Good->IsValid() && Error.Reason.empty() && Good->TextureCount==2);
    EXPECT(!Good->Find("Inactive") && Good->Find("Wind")->Position && !Good->Find("Wind")->IsEditable());
    EXPECT(Good->Find("Tint")->IsEditable() && Good->Find("Tint")->Index==1);
    EXPECT(Good->Find("Mask")->Coverage && Good->Find("Mask")->Position && !Good->Find("Mask")->Surface);
    EXPECT(Good->Inputs().UVs==38 && Good->Inputs().Payloads==2 && Good->Inputs().Data==6);
    EXPECT(Good->Body.find("GetValue(1).xyz")!=std::string::npos);
    std::reverse(Source.Inputs.begin(),Source.Inputs.end());
    const auto Other=CompileMaterialSurface(Source,Error);
    EXPECT(Other && Other->Body==Good->Body && Other->Silhouette==Good->Silhouette);
    auto Bad=Source;
    Bad.Inputs.push_back({"Wind",E::Float4});
    EXPECT(!CompileMaterialSurface(Bad,Error) && Error.Field=="Wind" && Error.Stage=="Declaration");
    Bad=Source;
    Bad.Inputs.push_back({"Alias",E::UV,37});
    EXPECT(!CompileMaterialSurface(Bad,Error) && Error.Field=="Alias");
    auto Invalid=*Good;
    Invalid.Bindings.back().Index=65535;
    EXPECT(!Invalid.IsValid());
    Invalid=*Good;
    Invalid.Bindings.front().Surface=!Invalid.Bindings.front().Surface;
    EXPECT(!Invalid.IsValid());
    Invalid=*Good;
    Invalid.Bindings.push_back(Invalid.Bindings.front());
    Invalid.Bindings.back().Name="Alias";
    EXPECT(!Invalid.IsValid());
    Bad=Source;
    Bad.Coverage="\nalpha*=SampleGrad(Mask,uv,dx,dy).a;";
    EXPECT(!CompileMaterialSurface(Bad,Error) && Error.Line==2 && Error.Stage=="Coverage" && Error.Field=="Mask");
    Bad=Source;
    Bad.Surface="surf.BaseColor=GetValue(UV);";
    EXPECT(!CompileMaterialSurface(Bad,Error) && Error.Material=="Grass" && Error.Field=="UV");
    Bad.Surface="surf.BaseColor=GetValue(Absent);";
    EXPECT(!CompileMaterialSurface(Bad,Error) && Error.Field=="Absent" && Error.Column>1);
    Bad.Surface="/*";
    EXPECT(!CompileMaterialSurface(Bad,Error));
    Bad.Surface="surf.Opacity=1;";
    EXPECT(!CompileMaterialSurface(Bad,Error));
    Bad.Surface="surf.BaseColor=GetValue(Tint + 1);";
    EXPECT(!CompileMaterialSurface(Bad,Error));
    Bad=Source;
    Bad.MaxDisplacement=NAN;
    EXPECT(!CompileMaterialSurface(Bad,Error));
    for (unsigned N=0; N<1000; ++N)
    {
        const auto Repeat=CompileMaterialSurface(Source,Error);
        EXPECT(Repeat && Repeat->Body==Good->Body && Repeat->Silhouette==Good->Silhouette);
    }
}

// Same batch and two sections per instance. Only the left instance changes
// eligibility for this view. Both opaque and masked pixels must agree on
// rejection, even when opaque motion comes from visibility reconstruction.
void TestInstanceHistory(FRun& Run, FCountProbe& Counts, unsigned Paths)
{
    using E = ERenderParticipation;
    FMeshAssetMeta Meta{};
    Meta.BoundsMin[0]=-.36f; Meta.BoundsMax[0]=.36f;
    Meta.BoundsMin[1]=-.4f; Meta.BoundsMax[1]=.4f;
    Meta.BoundingRadius=.54f;
    Meta.MaterialSlots={{"Left",Left},{"Right",Right}};
    Meta.Lods={{0,8,12,0,1.f,{{0,6,0},{6,6,1}}}};
    std::array Levels{MakeMesh<FStaticMeshLodPayload>(true)};
    for (auto& V:Levels.front().Vertices) V.UV0[0]=1;
    const FMeshSource Source{Mesh,0,&Meta,Levels,{}};
    std::array<FMeshInstance,2> Items{};
    Items[0].LocalTransform.Position.X=-.5;
    Items[1].LocalTransform.Position.X=.5;
    FMeshInstanceStreamView Stream{InstanceStreamId,1,Items};
    FInstancedStaticMeshProxy Group{};
    Group.Mesh=Mesh;
    FRenderProxy Proxy{};
    Proxy.Object=1;
    Proxy.RelativePosition.Z=.5f;
    Proxy.RelativeWorldAabb={{-.86f,-.4f,.5f},{.86f,.4f,.5f}};
    Proxy.VisibilityMask=Instances|Foliage;
    const std::array Bounds{.125f,.125f,0.f,0.f,0.f};
    const auto Backend=CreateBackend();
    EXPECT(Backend);
    auto& View=Run.View;
    View={};
    View.MaterialTime=.5f;
    FVisibility Vis;
    for (unsigned Path=0; Path<Paths; ++Path)
    {
        Vis.bShadeBinning=Path==2;
        Vis.SoftwareExtent=Path==3 ? 64u : 0u;
        View.Visibility=Path ? &Vis : nullptr;
        FTestSceneStream World;
        Items={};
        Items[0].Identity={1,1};
        Items[1].Identity={2,1};
        Items[0].LocalTransform.Position.X=-.5;
        Items[1].LocalTransform.Position.X=.5;
        const auto PublishItems=[&]
        {
            Group.Instances={InstanceStreamId,0,2,++Stream.Revision};
            Proxy.Payload=Group;
            FSceneInput Input{World.Publish({&Proxy,1}),{&Source,1},{&Stream,1},{},{},Materials};
            Input.MaterialDisplacements=Bounds;
            std::string Error;
            View.Scene=Backend->Build(Input,Error);
            EXPECT(View.Scene && View.Scene->Objects.size()==2);
        };
        const auto Draw=[&]
        {
            const auto G=Run.Enqueue(Instances,1,0);
            EXPECT(Run.Assets.Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
            Run.Read(G.Slot);
        };
        // Each sequence keeps a stable view purpose. Toggle a different
        // role on the control instance to catch cross-view invalidation.
        View.IndirectCapture=Path==2;
        const auto Role=View.IndirectCapture ? E::ContributeGI : E::MainView;
        for (unsigned Step=0; Step<9; ++Step)
        {
            // At constant material time a toggle moves the silhouette by
            // four pixels. The ordinary reprojection would report zero.
            const bool Displace=Step!=1;
            Items[0].Intent.Set(E::VertexDisplacement,Displace);
            Items[0].Intent.Set(Role,Step!=4);
            Items[0].VisibilityMask=Step==6 ? Foliage : Instances;
            Items[1].Intent.Set(View.IndirectCapture ? E::MainView : E::Capture,Step%2==0);
            Items[1].VisibilityMask=Step%2==0 ? unsigned(Instances) : Instances|Foliage;
            PublishItems();
            if (!Step) Draw(); // first accepted publication of this scene
            Draw();
            const auto Motion=Counts.ReadVelocity(Run.Assets.Device);
            for (unsigned K=0;K<Side*Side;++K)
            {
                const float X=(2.f*(K%Side)+1.f)/Side-1.f, Y=(2.f*(K/Side)+1.f)/Side-1.f;
                const bool Changed=X<0;
                const float Local=X-(Changed ? -.5f : .5f)-(!Changed || Displace ? .0625f : 0.f);
                const bool Drawn=std::abs(Local)<.36f && std::abs(Y)<.4f && (!Changed || (Step!=4 && Step!=6));
                const bool Reject=Changed && (Step==1 || Step==2 || Step==5 || Step==7);
                const auto Expected=!Drawn ? 0u : Reject ? 0xbc00u : 0x3c00u;
                if (Motion[K][3]!=Expected)
                {
                    std::fprintf(stderr,"History path=%u step=%u at %u,%u got=%x expected=%x\n",
                        Path,Step,K%Side,K/Side,Motion[K][3],Expected);
                    EXPECT(false);
                }
            }
        }
        // The same pair of positions can represent a permutation, physical
        // exchange, or death and replacement. Verify both material sections.
        for (unsigned Step=0;Step<6;++Step)
        {
            if (Step==0) std::swap(Items[0],Items[1]);
            if (Step==1) std::swap(Items[0].Identity,Items[1].Identity);
            if (Step==2) ++Items[0].Identity.Generation;
            if (Step==4) EXPECT(Items[0].OverrideMaterials.SetMaterial(0,Right)
                && Items[0].OverrideMaterials.SetMaterial(1,Left));
            if (Step!=3 && Step!=5) PublishItems();
            Draw();
            const auto Pixels=Counts.ReadVelocity(Run.Assets.Device);
            for (const unsigned X : {Side/6,Side/3,2*Side/3,5*Side/6})
            {
                const bool LeftHalf=X<Side/2;
                const auto& M=Pixels[Side*Side/2+X];
                if ((Step==2 || Step==4) && !LeftHalf) EXPECT(M[3]==0xbc00);
                else
                {
                    const int DX=Step==1 ? (LeftHalf ? 0x3800 : 0xb800) : 0;
                    EXPECT(M[3]==0x3c00 && (DX ? std::abs(int(M[0])-DX)<=1 : (M[0]&0x7fff)<=1));
                }
            }
        }
    }
}

// Material motion alone, with a stationary camera and no object history.
// Compare every sample, including uncovered pixels, to an analytic silhouette.
void TestAnimatedSurface(FRun& Run)
{
    auto& Host=Run.Assets;
    auto& Renderer=Host.Renderer;
    auto& Device=Host.Device;
    FAssets TextureOwner{Device,Renderer}, HeightOwner{Device,Renderer};
    auto& Detail=TextureOwner.Albedo;
    for (auto* Image : {&Detail,&HeightOwner.Albedo})
    {
        Image->Desc={1,1,1,ERHIFormat::R8G8B8A8_UNorm,ERHITextureUsage::Sampled|ERHITextureUsage::TransferDst,
            Image==&Detail ? "Test.Detail" : "Test.Displacement"};
        Image->Texture=Device.CreateTexture(Image->Desc);
        EXPECT(Image->Texture.IsValid() && Device.UploadTextureBlocking(Image->Texture,std::as_bytes(std::span(Red))));
        Image->BindlessIndex=Device.RegisterBindlessTexture(Image->Texture);
        EXPECT(Image->BindlessIndex!=KInvalidBindlessIndex);
    }
    std::vector<FSurface> Surfaces;
    for (const auto Id:Materials) Surfaces.push_back(FSurface{Id});
    auto& L=Surfaces[0];
    auto& R=Surfaces[1];
    L.Program.Body=R"glsl(
        vec3 a = SampleGrad(0,uv,dx,dy).rgb;
        vec3 b = SampleGrad(11,GetUV(1),GetUVDx(1),GetUVDy(1)).rgb * GetValue(6).x;
        surf.BaseColor = vec3(b.r,0.0,a.b);
    )glsl";
    // Repeated handles exercise descriptor aliasing without changing the
    // expected pixels or the unique texture byte budget.
    L.Program.TextureCount=12;
    L.Program.Name="Motion";
    L.Program.Bindings={{"Reach",EMaterialInput::Float4,0,true,false,false},
        {"Intensity",EMaterialInput::Float4,6,false,false,true}};
    L.Samples.assign(12,Detail);
    L.Samples[0]=Host.Albedo;
    L.Samples[2]=HeightOwner.Albedo;
    R.Program.TextureCount=3;
    R.Samples.assign(3,Detail);
    L.Values.resize(7);
    R.Values.resize(1);
    L.Values[0]=R.Values[0]={.125f,0,0,0};
    L.Values[6]={.5f,0,0,0};
    R.Color={0,1,0,1};
    R.Blend=ESurfaceBlend::Masked;
    L.Program.Silhouette.MaxDisplacement=R.Program.Silhouette.MaxDisplacement=.125f;
    L.Program.Silhouette.WorldPositionOffset=R.Program.Silhouette.WorldPositionOffset=
        "offset.x=GetValue(0).x*time*SampleLevel(2,GetUV(0),0.0).r;";
    // At t=1 retain half the raster samples in the last UV quarter.
    // At t=.5 the other three quarters hit the exact coverage threshold.
    R.Program.Silhouette.Coverage=R"glsl(
        if (floatBitsToUint(time)==0x80000000u) alpha=0.0;
        else alpha *= SampleLevel(2,GetUV(0),0.0).r*(1.0-time*(1.0-step(0.5,uv0.x)));
        if (time==1.) alpha=OrderedCoverage(.5*alpha);
    )glsl";
    auto Invalid=L.Program;
    for (const auto* Bad : {"GetUV(65535)", "GetColor(-1)", "GetData(1+1)", "GetValue(time)",
                            "SampleLevel(0x0,uv0,0.)", "SampleGrad(0,uv0,uv0,uv0)", "GetUVDx(1)"})
    {
        Invalid.Silhouette.WorldPositionOffset=Bad;
        EXPECT(!Invalid.IsValid());
    }
    Invalid=L.Program;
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
    Owned.Attach(Geometry,Counts);
    WaitForPrograms(Geometry,*Renderer.GetMaterial());
    EXPECT(!Geometry.SetSurfaceValue(Materials[0],0,{}));
    EXPECT(!Geometry.SetSurfaceValue(Materials[0],6,{NAN,1,1,1}));
    EXPECT(!Geometry.SetSurfaceValue(Materials[0],7,{}));
    EXPECT(!Geometry.SetSurfaceValue(Materials[0],"Reach",{}));
    EXPECT(!Geometry.SetSurfaceValue(Materials[0],"Unknown",{}));
    EXPECT(Geometry.SetSurfaceValue(Materials[0],"Intensity",{1,0,0,0}));
    struct FScopedFeature
    {
        FRenderer& Renderer;
        IRenderFeature& Feature;
        FScopedFeature(FRenderer& R,IRenderFeature& F):Renderer(R),Feature(F) { EXPECT(R.AttachExternalFeature(&F)); }
        ~FScopedFeature() { (void)Renderer.DetachExternalFeature(&Feature); }
    } A(Renderer,Projection);
    std::optional<FScopedFeature> B(std::in_place,Renderer,Depth), C(std::in_place,Renderer,Reader);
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
    View.MaterialTime=NAN;
    Reject();
    View.MaterialTime=INFINITY;
    Reject();
    View.MaterialTime=0;
    Depth.FlipTime=true;
    Reject();
    Depth.FlipTime=false;
    FVisibility Vis;
    const auto Animated=View.Scene;
    auto Stationary=std::make_shared<FScene>(*Animated);
    for (auto& Item:Stationary->Candidates)
    {
        // Preserve the material row, including its time-dependent mask.
        // Exercise both packed exceptions at once on the masked section.
        Item.Intent.Set(ERenderParticipation::VertexDisplacement,false);
        if (Item.VisibilityMask==Static && Item.Draw.MaterialIndex==1)
            Item.Intent.Set(ERenderParticipation::ReceiveShadow,false);
    }
    const auto DetailBytes=RHI::Texture2DPayloadBytes(Detail.Desc);
    const auto ColorBytes=RHI::Texture2DPayloadBytes(Host.Albedo.Desc)+DetailBytes;
    View.Residency.MaterialTextureBytes=ColorBytes;
    Reject(); // The same budget is sufficient only when no row can sample the displacement image.
    const unsigned Paths=Renderer.GetResolvedCaps().Raw.bShaderBufferInt64Atomics ? 4u : 3u;
    for (unsigned Path=0;Path<Paths;++Path)
    for (bool Displace:{true,false})
    {
        View.Scene=Displace ? Animated : Stationary;
        View.Residency.MaterialTextureBytes=ColorBytes+(Displace ? DetailBytes : 0);
        Vis.bShadeBinning=Path==2;
        Vis.SoftwareExtent=Path==3 ? 64u : 0u;
        View.Visibility=Path ? &Vis : nullptr;
        std::vector<float> Depths(Side*Side);
        float Previous=0;
        View.MaterialTime=Previous;
        const auto Seed=Run.Enqueue(Static,1,0);
        EXPECT(Renderer.WaitForSubmissions() && Seed.GetStatus()==ERDGSubmitStatus::Accepted);
        EXPECT(Counts.MaterialTextures==2u+unsigned(Displace)
            && Counts.MaterialTextureBytes==View.Residency.MaterialTextureBytes);
        // Rejection after the geometry declaration must not advance the
        // material clock for either coverage or WPO.
        View.MaterialTime = .625f;
        Counts.Reject = FCountProbe::EReject::BeforeExecute;
        Run.Tasks.Advance(Run.Tasks.Frame()+1);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&View}));
        Counts.Reject = FCountProbe::EReject::None;
        for (const float Time : {0.f,1.f,.5f,.5f,0.f,-0.f,0.f})
        {
            View.MaterialTime=Time;
            const auto G=Run.Enqueue(Static,1,0);
            EXPECT(Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
            Run.Read(G.Slot);
            const auto Motion=Counts.ReadVelocity(Device);
            EXPECT(Device.ReadbackBuffer(Reader.Buffer,std::as_writable_bytes(std::span(Depths))));
            for (unsigned K=0;K<Side*Side;++K)
            {
                const float X=(2.f*(K%Side)+1.f)/Side-1.f-(Displace ? .125f*Time : 0.f);
                const float Y=(2.f*(K/Side)+1.f)/Side-1.f;
                const bool Retained = X>.27f && ((K%Side + K/Side) & 1u)==0;
                const bool Inside=std::abs(X)<.36f && std::abs(Y)<.4f && (X<0 || (!std::signbit(Time) && (Retained || Time<=.5f)));
                const bool InvalidHistory=Inside && X>0 && ((!Retained && Previous>.5f) || std::signbit(Previous));
                const FPixel Expected=Inside ? (X<0 ? FPixel{255,0,255,255} : Green) : Clear;
                FPixel Actual{};
                std::memcpy(Actual.data(),Run.Pixels.data()+K*4,4);
                const auto& M=Motion[K];
                const float Delta=Displace ? Previous-Time : 0.f;
                const int DX=Delta==0.f ? 0 : (Delta<0 ? 0x8000 : 0)+(std::abs(Delta)==1.f ? 0x2c00 : 0x2800);
                const bool CorrectVelocity=InvalidHistory ? M[3]==0xbc00
                    : !Inside ? M==FCountProbe::FHalfPixel{}
                    : M[3]==0x3c00 && std::abs(int(M[2])-0x3800)<=1 && (M[1]&0x7fff)<=1
                      && (DX ? std::abs(int(M[0])-DX)<=1 : (M[0]&0x7fff)<=1);
                if (Actual!=Expected || std::abs(Depths[K]-(Inside ? .5f : 0.f))>1.e-5f || !CorrectVelocity)
                {
                    std::fprintf(stderr,"Material path=%u wpo=%d time=%g->%g at %u,%u inside=%d color=%u,%u,%u,%u depth=%g motion=%x,%x,%x,%x\n",
                        Path,int(Displace),Previous,Time,K%Side,K/Side,int(Inside),Actual[0],Actual[1],Actual[2],Actual[3],Depths[K],M[0],M[1],M[2],M[3]);
                    EXPECT(false);
                }
            }
            Previous=Time;
        }
    }
    View.Residency.MaterialTextureBytes=UINT64_MAX;
    std::printf("GPUDriven animated surface verified paths=%u wpo=on,off pixels=%u\n",Paths,Paths*14*Side*Side);
    // One pixel of camera movement flips the ordered half-coverage pattern.
    // Both frames have identical material time and no displacement.
    View.Scene=Stationary;
    View.Visibility=nullptr;
    View.MaterialTime=1.f;
    const auto SeedShift=Run.Enqueue(Static,1,2.f/Side);
    EXPECT(Renderer.WaitForSubmissions() && SeedShift.GetStatus()==ERDGSubmitStatus::Accepted);
    Run.Read(SeedShift.Slot);
    const auto PriorImage=Run.Pixels;
    Projection.PreviousOffset=2.f/Side;
    const auto Shifted=Run.Enqueue(Static,1,0);
    EXPECT(Renderer.WaitForSubmissions() && Shifted.GetStatus()==ERDGSubmitStatus::Accepted);
    Run.Read(Shifted.Slot);
    const auto ShiftMotion=Counts.ReadVelocity(Device);
    unsigned Changed=0;
    for (unsigned Y=Side/2-10;Y<Side/2+10;++Y)
    for (unsigned X=Side/2+18;X<Side/2+22;++X)
    {
        if ((X+Y)&1u) continue;
        const auto I=Y*Side+X;
        FPixel Prev{},Now{};
        std::memcpy(Prev.data(),PriorImage.data()+(I+1)*4,4);
        std::memcpy(Now.data(),Run.Pixels.data()+I*4,4);
        if (ShiftMotion[I][3]!=0xbc00 || Prev!=Clear || Now!=Green)
            std::fprintf(stderr,"Ordered x=%u y=%u motion=%x,%x,%x,%x prior=%d current=%d\n",X,Y,
                ShiftMotion[I][0],ShiftMotion[I][1],ShiftMotion[I][2],ShiftMotion[I][3],Prev[1],Now[1]);
        EXPECT(Prev==Clear && Now==Green && ShiftMotion[I][3]==0xbc00);
        ++Changed;
    }
    EXPECT(Changed==40);
    Projection.PreviousOffset=0;
    std::printf("GPUDriven ordered coverage newly visible=%u\n",Changed);
    TestInstanceHistory(Run,Counts,Paths);
    C.reset();
    B.reset();
    // A and B share a graph and a stable camera but have opposite jitter.
    // At x+0.75 in the old stable projection A sampled x+1, B sampled x.
    // Restore B first. Swapping by array index inverts both validity bits.
    View={};
    View.Scene=Stationary;
    View.Heights={&Host.HeightImage,1};
    View.MaterialTime=1.f;
    Projection.Pair=Counts.CaptureMotion=true;
    for (bool Swap : {false,true})
    {
        Projection.SwapCaptures=Swap;
        const auto Frame=Run.Enqueue(Static,1,0);
        EXPECT(Renderer.WaitForSubmissions() && Frame.GetStatus()==ERDGSubmitStatus::Accepted);
        Run.Read(Frame.Slot);
    }
    const auto PairMotion=Counts.ReadCaptures(Device);
    EXPECT(PairMotion[0][3]==0x3c00 && PairMotion[1][3]==0xbc00);
    std::puts("GPUDriven ordered coverage reordered captures=2");
    Run.View={};
    EXPECT(Owned.Release());
}
