// Copyright (c) 2026 Maho Engine contributors.
// Included inside LiveShadowTest. The three cameras consume one scene.
#pragma once

// Positive X is textured on the caster. Shift it across the receiver,
// dissolve it, then recover the same pattern from a constant-hole row.
FMaterialSilhouettes TestSilhouettes()
{
    FMaterialSilhouettes Table;
    EXPECT(Table.Add({
        "if (time == 1.0) offset.x = (GetValue(3).x + GetValue(1).x) * GetData(3).x * GetColor(4).a"
        " * SampleLevel(1, GetUV(12), 0.0).a;",
        "if (time == 2.0) alpha = 0.0;"
        "if (time == 3.0) alpha = (1.0 - SampleLevel(2, GetUV(37), 0.0).a)"
        " * GetColor(4).a * GetData(3).x * GetValue(3).y;", .36f}) == 1);
    EXPECT(Table.Add({"if (time == 3.0) offset.x = .0625 * SampleLevel(1,uv0,0.0).r;",
        "if (time == 0.0) alpha = 0.0;", .0625f}) == 2);
    return Table;
}

struct FSnapshotShadows final : IRenderFeature
{
    struct FVersion
    {
        std::unique_ptr<Sh::ICascadeCasters> Cascaded;
        std::unique_ptr<Sh::IVirtualCasters> Virtual;
    };

    std::array<FVersion, 20> Versions;
    float MaterialTime = 0;
    FVersion* Active = nullptr;
    std::unique_ptr<VirtualShadow::ILiveShadowMap> Map;
    std::array<FView, 2> Views{};
    FLighting Reference{};
    std::uint64_t Revision = 0;

    std::string_view GetName() const noexcept override { return "Test.SnapshotShadows"; }
    std::int32_t GetOrder() const noexcept override { return -1; }
    bool OnAttach(const FRenderContext& Context) override
    {
        std::string Error;
        Map = VirtualShadow::CreateLive(Context, {2, 16, 8, TestSilhouettes()}, Error);
        return bool(Map);
    }
    void OnDetach(const FRenderContext&) noexcept override
    {
        if (Map) Map->Shutdown();
        Map.reset();
        Active = nullptr;
        Versions = {};
    }
    void OnDeviceFault() noexcept override
    {
        if (Map) Map->OnDeviceFault();
        Map.reset();
        for (auto& Version : Versions)
        {
            if (Version.Cascaded) Version.Cascaded->OnDeviceFault();
            if (Version.Virtual) Version.Virtual->OnDeviceFault();
        }
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& Board = *Ctx.Blackboard;
        const auto* Main = Board.Find<FView>();
        if (!Main || !Main->Lighting || !Active || !Map) return Ctx.RequestAbort();
        const Sh::FShadowView View{Main->ViewProjection, Main->Lighting->Camera,
            {-Main->Sun[0], -Main->Sun[1], -Main->Sun[2]}, MaterialTime};
        // Both helpers must copy the view and settings before returning.
        const std::array Distances{2.f};
        const auto* CSM = FCSMPolicy::Prepare(Ctx.Builder, View, *Active->Cascaded, {Distances, 1.f});
        VirtualShadow::FClipmapResolution Resolution{};
        Resolution.NearRadius = 16;
        Resolution.Levels = 1;
        Resolution.Border = 0;
        const auto* Request = Sh::FVSMTraits::Prepare(Ctx.Builder, View, *Active->Virtual,
            *Map, {Resolution, VirtualShadow::FShadowFilter{2.e-7f, 0, 4, 1.f}});
        if (!CSM || !CSM->Geometry || !Request || !Request->Live || !Request->Live->Revision)
            return Ctx.RequestAbort();
        using FCaptureRequests = std::array<const Sh::FCSMRequest*, 2>;
        const auto* Cascades = Ctx.Builder.AllocObject<FCaptureRequests>(FCaptureRequests{CSM, nullptr});
        if (!Cascades) return Ctx.RequestAbort();
        Revision = Request->Live->Revision;
        Views.fill(*Main);
        Reference = *Main->Lighting;
        Reference.bRequireShadows = false;
        Views[1].Lighting = &Reference;
        Board.Emplace<FCaptures>(FCaptures{Views});
        Board.Emplace<Sh::TShadowRequests<Sh::FVSMTraits>>().Main = Request;
        Board.Emplace<Sh::TShadowRequests<FCSMPolicy>>().Captures = *Cascades;
    }
};

void CheckCasterUploadInterleave(FRun& Run, const FSnapshotShadows::FVersion& Casters, bool ExecuteSecondFirst)
{
    auto& RDG = *Run.Assets.Renderer.GetRDG();
    const auto Frame = Run.Tasks.Frame() + 1;
    EXPECT(Run.Tasks.Advance(Frame).Frame == Frame);
    FRDGBuilder A(RDG);
    for (std::size_t I = 1; I < RDG.GetSlotCount(); ++I)
    {
        FRDGBuilder Skip(RDG);
        EXPECT(Skip.IsValid());
    }
    FRDGBuilder B(RDG);
    EXPECT(A.GetSlot() == B.GetSlot() && A.GetGraphId() != B.GetGraphId());
    const auto Import = [&](FRDGBuilder& Graph)
    {
        const std::array<FShaderMatrix4, 1> Projection{FVertexObjectData::Identity};
        Sh::FCascadeGeometry Cascades{};
        VirtualShadow::FPageGeometry Pages{};
        EXPECT(Casters.Cascaded->Import(Graph.View(), Projection, 1024, Cascades));
        EXPECT(Casters.Virtual->Import(Graph.View(), Pages));
        EXPECT(Cascades.Vertices.IsValid() && Pages.Vertices.IsValid());
    };
    const auto Submit = [&](FRDGBuilder& Graph)
    {
        const auto Result = Graph.Execute(Run.Tasks);
        EXPECT(Result && RDG.WaitForSubmissions() && Result.GetStatus() == ERDGSubmitStatus::Accepted);
        FRDGGraphInspectSnapshot Snapshot{};
        EXPECT(RDG.GetLastCompiledGraphSnapshot(Snapshot) && Snapshot.GraphId == Result.GraphId);
        for (const auto Name : {"CSM.UploadGeometry", "GPUDriven.UploadShadowGeometry"})
        {
            EXPECT(std::ranges::count_if(Snapshot.Passes, [Name](const auto& Pass)
                { return Pass.bAlive && Pass.Name == Name; }) == 1);
        }
    };
    Import(A);
    Import(B);
    if (ExecuteSecondFirst) Submit(B);
    // Before B is scheduled, a second import in A must not duplicate its
    // uploads. After B is accepted, it must not release A's staging pins.
    Import(A);
    Submit(A);
    if (!ExecuteSecondFirst) Submit(B);
}

void CheckSnapshotShadows(FRun& Run, FProbe& Probe, const std::vector<FSurface>& Surfaces)
{
    auto& Renderer = Run.Assets.Renderer;
    auto& Device = Run.Assets.Device;
    FSnapshotShadows Source;
    auto Scene = *Run.View.Scene;
    // Sparse indices and non-normalized data exercise the full input paths.
    // Only the WPO uses UV12. UV37 must be interpolated for per-pixel coverage.
    const auto Count = static_cast<std::uint32_t>(Scene.Vertices.size());
    std::vector<FShaderFloat2> UV12(Count, {.125f,.5f}), UV37;
    for (const auto& V : Scene.Vertices) UV37.push_back({V.UV0[0], V.UV0[1]});
    std::vector<FShaderFloat4> Colors(Count, {0,1,0,.5f}), Data(Count, {2,0,0,0});
    const std::array Streams{FVertexChannel::UV(37, UV37), FVertexChannel::Data(3, Data),
        FVertexChannel::UV(12, UV12), FVertexChannel::Color(4, Colors, EVertexChannelFormat::Float4)};
    Scene.Channels = {};
    EXPECT(Scene.Channels.Append(0, Count, Streams));
    // Both rows instance the same source quad. Reverse their declaration
    // order so the packed programmable prefix must move ahead of static
    // geometry without changing which object, UVs or material each uses.
    auto StaticQuad = std::ranges::find(Scene.Candidates, Distant, &FCandidate::VisibilityMask);
    auto MovingQuad = std::ranges::find(Scene.Candidates, Leaf, &FCandidate::VisibilityMask);
    EXPECT(StaticQuad != Scene.Candidates.end() && MovingQuad != Scene.Candidates.end());
    StaticQuad->Draw.MaterialIndex = 1;
    EXPECT(StaticQuad->Draw.VertexOffset == MovingQuad->Draw.VertexOffset && StaticQuad->Batch == MovingQuad->Batch);
    if (StaticQuad > MovingQuad)
    {
        std::iter_swap(StaticQuad, MovingQuad);
        std::swap(StaticQuad, MovingQuad);
    }
    const auto BeforeBuild = Device.GetCounters();
    {
        // Keep one complete NanoMesh table while filtering its instances.
        // Three indices per anchor distinguish the replacement from the
        // source quad, including when only one instance remains selected.
        FNanoMeshAsset Triangle;
        Triangle.Positions = {{-.36f,-.4f,0},{.36f,-.4f,0},{.36f,.4f,0}};
        Triangle.UV0 = {{0,.5f},{1,.5f},{1,.5f}};
        Triangle.Indices = {0,1,2};
        Triangle.Clusters.emplace_back().IndexCount = 3;
        std::vector<FNanoSection> Bindings;
        for (std::uint32_t I = 0; I < Scene.Candidates.size(); ++I) Bindings.push_back({I,&Triangle});
        const auto Saved = StaticQuad->Intent;
        StaticQuad->Intent.Set(Gameplay::ERenderParticipation::CastShadow, false);
        std::string Error;
        const auto CheckBindings = [&](std::uint32_t Mask, unsigned ExpectedCasters)
        {
            const auto Casters = CreateVirtualCasters(Device.ResourceAccess(), {Scene, Surfaces, Mask}, Error, Bindings);
            EXPECT(Casters && Error.empty());
            FRDGBuilder Draft(*Renderer.GetRDG());
            VirtualShadow::FPageGeometry Pages{};
            EXPECT(Casters->Import(Draft.View(), Pages));
            EXPECT(Pages.ClusterCount == ExpectedCasters && Pages.IndexCount == 3u * ExpectedCasters);
            EXPECT(Pages.Vertices.IsValid() == bool(ExpectedCasters));
            Draft.Abort();
        };
        CheckBindings(Leaf | Glass | Distant, 1);
        CheckBindings(Glass | Distant, 0);
        CheckBindings(0, 0);
        StaticQuad->Intent = Saved;
        CheckBindings(Leaf | Glass | Distant, 2);
        const auto SavedMask = StaticQuad->VisibilityMask;
        StaticQuad->VisibilityMask = 0; // disjoint proxy and instance layers
        CheckBindings(Leaf | Glass | Distant, 1);
        StaticQuad->VisibilityMask = SavedMask;
        // Filtering even the entire scene must not hide bad bindings.
        const FShadowScene Empty{Scene, Surfaces, 0};
        Bindings.push_back(Bindings.front());
        EXPECT(!CreateVirtualCasters(Device.ResourceAccess(), Empty, Error, Bindings) && !Error.empty());
        Bindings.back().Candidate = UINT32_MAX;
        EXPECT(!CreateVirtualCasters(Device.ResourceAccess(), Empty, Error, Bindings) && !Error.empty());
        Bindings.pop_back();
        Bindings.front().Asset = nullptr;
        EXPECT(!CreateVirtualCasters(Device.ResourceAccess(), Empty, Error, Bindings) && !Error.empty());
    }
    const auto Build = [&](unsigned Index, const std::vector<FSurface>& Rows,
                           std::uint32_t Mask = Leaf | Glass | Distant,
                           FVirtualCasterHistory* History = nullptr)
    {
        auto& V = Source.Versions[Index];
        const FShadowScene Input{Scene, Rows, Mask};
        std::string Error;
        V.Cascaded = CreateCascadeCasters(Device.ResourceAccess(), Input, Error);
        if (!V.Cascaded) std::fprintf(stderr, "Snapshot CSM: %s\n", Error.c_str());
        EXPECT(V.Cascaded && Error.empty());
        V.Virtual = CreateVirtualCasters(Device.ResourceAccess(), Input, Error, {}, 1024, History);
        if (!V.Virtual) std::fprintf(stderr, "Snapshot VSM: %s\n", Error.c_str());
        EXPECT(V.Virtual && Error.empty());
    };
    {
        // Replace just the caster material. The immutable Gameplay packet, its
        // revision, visibility mask, view and all receiver data stay unchanged.
        auto Rows = Surfaces;
        Build(0, Rows);
        Rows[0].Program.Silhouette = TestSilhouettes().Programs.front();
        Rows[0].Program.TextureCount = 3;
        Rows[0].Samples.assign(3, Rows[0].Albedo);
        Rows[0].Values.resize(4);
        Rows[0].Values[3] = {-.36f,1,0,0};
        Rows[2].Program.Silhouette = TestSilhouettes().Programs.back();
        Rows[2].Program.TextureCount = 2;
        Rows[2].Samples.assign(2, Rows[0].Albedo);
        Rows[2].Blend = ESurfaceBlend::Masked;
        const auto Reject = [&](const auto& Invalid, std::uint32_t Mask = Leaf)
        {
            std::string Error;
            const FShadowScene Input{Scene, Invalid, Mask};
            EXPECT(!CreateCascadeCasters(Device.ResourceAccess(), Input, Error) && !Error.empty());
            EXPECT(!CreateVirtualCasters(Device.ResourceAccess(), Input, Error) && !Error.empty());
        };
        auto Invalid = Rows;
        Invalid[0].Samples.pop_back();
        Reject(Invalid);
        Invalid = Rows;
        Invalid[0].Samples[2].BindlessIndex = KInvalidBindlessIndex;
        Reject(Invalid);
        Invalid = Rows;
        Invalid[0].Values[3][1] = std::numeric_limits<float>::infinity();
        Reject(Invalid);
        Invalid[0].Values.pop_back();
        Reject(Invalid);
        Build(5, Rows, Leaf | Distant);
        Build(7, Rows, Patch);
        {
            // Program inputs can be sparse. Slot 3 is read. Slot 0 and
            // material color do not contribute to this silhouette.
            FVirtualCasterHistory History;
            History.ImageRevision = 1;
            auto Tracked = Rows;
            const auto Publish = [&]()
            {
                std::string Error;
                auto Packet = CreateVirtualCasters(Device.ResourceAccess(),
                    {Scene, Tracked, Leaf}, Error, {}, 1, &History);
                EXPECT(Packet && Error.empty() && Packet->CacheRevision());
                return Packet;
            };
            const auto Key = Publish()->CacheRevision();
            Tracked[0].Values[0][0] = .4f;
            Tracked[0].Color.X = .125f;
            EXPECT(Publish()->CacheRevision() == Key);
            Tracked[0].Values[3][0] = -.25f;
            const auto Edited = Publish()->CacheRevision();
            EXPECT(Edited != Key);
            ++History.ImageRevision; // same bindless slot, edited texels
            const auto NewImage = Publish()->CacheRevision();
            EXPECT(NewImage != Edited && Publish()->CacheRevision() == NewImage);
            History.ImageRevision = 0;
            const auto Unknown = Publish()->CacheRevision();
            EXPECT(Unknown != NewImage && Publish()->CacheRevision() != Unknown);

            // A programmable mask that does not read the clock still
            // needs its shader table. Motion alone cannot evict it.
            Tracked[0].Program.Silhouette = {{}, "alpha *= GetValue(3).y;", 0.f};
            const auto Still = Publish();
            FRDGBuilder Draft(*Renderer.GetRDG());
            VirtualShadow::FPageGeometry Pages{};
            EXPECT(Still->Import(Draft.View(), Pages));
            EXPECT(Pages.Silhouettes && Pages.TimeInvariant && Pages.AnimatedBounds.empty());
            Draft.Abort();
        }
        // Hide from both camera types, keep casting and disable only WPO.
        // The distant instance keeps the same material and displacement.
        using P = Gameplay::ERenderParticipation;
        const auto Saved = MovingQuad->Intent;
        MovingQuad->Intent.Set(P::MainView, false);
        MovingQuad->Intent.Set(P::Capture, false);
        MovingQuad->Intent.Set(P::ReceiveShadow, false);
        MovingQuad->Intent.Set(P::VertexDisplacement, false);
        StaticQuad->Draw.MaterialIndex = MovingQuad->Draw.MaterialIndex;
        Build(8, Rows, Leaf | Distant);
        // The disabled caster still reads coverage slots 2 and 3. Only the
        // displaced instance sharing its material needs either slot 1.
        auto CoverageOnly = Rows;
        CoverageOnly[0].Samples[1] = {};
        CoverageOnly[0].Values[1][0] = std::numeric_limits<float>::infinity();
        Build(18, CoverageOnly, Leaf);
        Reject(CoverageOnly, Leaf | Distant);
        Invalid = CoverageOnly;
        Invalid[0].Samples[2] = {};
        Reject(Invalid);
        Invalid = CoverageOnly;
        Invalid[0].Values[3][1] = std::numeric_limits<float>::infinity();
        Reject(Invalid);
        // Coverage can also be procedural. Neither backend may insist on
        // any image (or schedule a texture read) for this programmable row.
        auto Procedural = Rows;
        Procedural[2].Albedo = {};
        Procedural[2].Color.W = 1;
        Procedural[2].Samples.clear();
        MovingQuad->Draw.MaterialIndex = 2;
        Build(19, Procedural, Leaf);
        MovingQuad->Draw.MaterialIndex = 0;
        StaticQuad->Draw.MaterialIndex = 1;
        MovingQuad->Intent.Set(P::CastShadow, false);
        Build(9, Rows, Leaf);
        MovingQuad->Intent.Set(P::CastShadow, true);
        // A disabled displacement-only program needs no auxiliary streams,
        // registered sample slots, animated bounds or updates as time changes.
        Rows[0].Program.Silhouette.Coverage.clear();
        Rows[0].Samples.clear();
        Rows[0].Values.clear();
        Build(10, Rows, Leaf);
        MovingQuad->Intent = Saved;
        Rows[2] = Surfaces[2];
        Rows[0].Program.Silhouette = {};
        Rows[0].Program.TextureCount = 0;
        Rows[0].Samples.clear();
        Rows[0].Values.clear();
        Rows[0].UVScaleOffset = {1, 1, 0, 0};
        Build(1, Rows);
        // At U=1.125 clamp selects the last texel (hole), repeat would
        // select the first (opaque). Both backends must agree.
        Rows[0].UVScaleOffset = {0, 1, 1.125f, 0};
        Build(4, Rows);
        Rows[0].Albedo = {};
        Rows[0].Color.W = .49f;
        Build(2, Rows);
        Rows[0].Program.Silhouette = TestSilhouettes().Programs.front();
        Rows[0].Program.TextureCount = 3;
        Rows[0].Samples.assign(3, Surfaces[0].Albedo);
        Rows[0].Values.resize(4);
        Rows[0].Values[3] = {-.36f,1,0,0};
        Rows[2].Program.Silhouette = TestSilhouettes().Programs.back();
        Rows[2].Blend = ESurfaceBlend::Masked;
        Build(6, Rows, Leaf);
        Rows[2] = Surfaces[2];
        Rows[0].Program.Silhouette = {};
        Rows[0].Program.TextureCount = 0;
        Rows[0].Samples.clear();
        Rows[0].Values.clear();
        Rows[0].Color.W = Rows[0].AlphaCutoff;
        Build(3, Rows);
    }
    {
        // Publish the whole sequence before drawing. No single mutable
        // history cursor can stand in for what a particular view accepted.
        FVirtualCasterHistory History;
        auto Rows = Surfaces;
        Rows[2].Blend = ESurfaceBlend::Masked;
        auto Quad = std::ranges::find(Scene.Candidates, Patch, &FCandidate::VisibilityMask);
        EXPECT(Quad != Scene.Candidates.end());
        const auto Saved = Quad->Intent;
        using P = Gameplay::ERenderParticipation;
        Build(11, Rows, Patch, &History);
        Rows[2].Roughness = .75f;
        Quad->Intent.Set(P::ReceiveShadow, false);
        Quad->Intent.Set(P::MainView, false);
        Build(12, Rows, Patch, &History);
        EXPECT(Source.Versions[11].Virtual->CacheRevision() == Source.Versions[12].Virtual->CacheRevision());
        const auto Prior = History.Last;
        std::string Error;
        Rows[2].AlphaCutoff = 2.f;
        EXPECT(!CreateVirtualCasters(Device.ResourceAccess(), {Scene,Rows,Patch}, Error, {}, 1024, &History));
        EXPECT(!Error.empty() && History.Last == Prior);
        Rows[2].AlphaCutoff = .5f;
        Quad->Intent.Set(P::CastShadow, false);
        Build(13, Rows, Patch, &History);
        Quad->Intent = Saved;
        Build(14, Rows, Patch, &History);
        Rows[2].Color.W = .25f;
        Build(15, Rows, Patch, &History);
        Rows[2].Color.W = 1.f;
        Build(16, Rows, Patch, &History);
        auto& Position = Scene.Objects[Quad->Draw.ObjectIndex].World[12];
        Quad->Center[0] = Position = -Position;
        Build(17, Rows, Patch, &History);
        Quad->Center[0] = Position = -Position;
    }
    EXPECT(Device.GetCounters().Readbacks == BeforeBuild.Readbacks
        && Device.GetCounters().BlockingUploads == BeforeBuild.BlockingUploads);

    FCountProbe Readback;
    auto Light = *Run.View.Lighting;
    Light.Camera[2] = 2.f;
    Light.bRequireShadows = true;
    EXPECT(Renderer.AttachExternalFeature(&Source));
    struct FGuard
    {
        FRun& Host;
        FProbe& Pass;
        FSnapshotShadows& Source;
        FView Saved;
        FCountProbe* Capture = nullptr;
        ~FGuard()
        {
            Host.View = std::move(Saved);
            Pass.Reject = FProbe::EReject::None;
            auto& Owner = Host.Assets.Renderer;
            if ((Capture && !Owner.DetachExternalFeature(Capture)) || !Owner.DetachExternalFeature(&Source))
                Owner.Shutdown();
        }
    } Guard{Run, Probe, Source, Run.View};
    EXPECT(Renderer.AttachExternalFeature(&Readback));
    Guard.Capture = &Readback;
    Run.View.Lighting = &Light;
    Run.View.VisibilityMask = Receiver;
    Source.Active = &Source.Versions.front();
    {
        // Two live builders, no stale pointer after abort. Even a request
        // with no graph handles yet must belong to its declaring graph.
        FRDGBuilder First(*Renderer.GetRDG()), Second(*Renderer.GetRDG());
        const Sh::FShadowView Camera{FVertexObjectData::Identity, {0,0,2}, {0,0,-1}};
        const auto* V = Sh::FVSMTraits::Prepare(First.View(), Camera, *Source.Active->Virtual, *Source.Map);
        EXPECT(V && V->Matches(First.View()) && !V->Matches(Second.View()));
        const std::array Far{2.f};
        const auto* C = FCSMPolicy::Prepare(First.View(), Camera, *Source.Active->Cascaded, {Far});
        EXPECT(C && C->Matches(First.View(),1024) && !C->Matches(First.View(),128)
            && !C->Matches(Second.View(),1024));
        Sh::FCascadeGeometry Cascades{};
        VirtualShadow::FPageGeometry Pages{};
        const auto& Mixed = Source.Versions[5];
        const std::array<FShaderMatrix4,1> Projection{FVertexObjectData::Identity};
        EXPECT(Mixed.Cascaded->Import(First.View(), Projection, 1024, Cascades));
        EXPECT(Mixed.Virtual->Import(First.View(), Pages));
        EXPECT(Cascades.ProgramVertexCount == 4 && Pages.ProgramVertexCount == 4 && Pages.VertexCount == 8);
        EXPECT(First.View().GetBufferSize(Cascades.Vertices) == 8 * sizeof(Sh::FCascadeVertex));
        const Sh::FSilhouetteLayout Fields(TestSilhouettes());
        EXPECT(First.View().GetBufferSize(Cascades.ProgramInputs)
            == 4 * (Fields.VertexWords() * 4 + Fields.MaterialWords()));
        EXPECT(First.View().GetBufferSize(Pages.Materials)
            == 4 * (Fields.VertexWords() * 4 + (Fields.MaterialWords() + 8) * 2));
        const auto& Procedural = Source.Versions[19];
        Sh::FCascadeGeometry NoImages{};
        VirtualShadow::FPageGeometry NoSamples{};
        EXPECT(Procedural.Cascaded->Import(Second.View(), Projection, 1024, NoImages));
        EXPECT(Procedural.Virtual->Import(Second.View(), NoSamples));
        EXPECT(NoImages.Silhouettes && NoSamples.Silhouettes && NoImages.Textures.empty()
            && NoSamples.Textures.empty());
    }
    CheckCasterUploadInterleave(Run, Source.Versions[5], false);
    CheckCasterUploadInterleave(Run, Source.Versions[6], true);
    const auto Submit = [&] { return Run.Enqueue(Receiver, 1, 0); };

    // Both staged uploads must survive an abandoned graph, failed admission,
    // and a graph that was scheduled but rejected during parallel recording.
    const auto BeforeAbort = Device.GetCounters();
    for (auto Stage : {FProbe::EReject::Abort, FProbe::EReject::Admission})
    {
        Probe.Declared = false;
        Probe.Reject = Stage;
        const auto Number = Run.Tasks.Frame() + 1;
        EXPECT(Run.Tasks.Advance(Number).Frame == Number);
        EXPECT(!Renderer.RenderFrame(Run.Tasks, {.UserFrameData=&Run.View}) && Probe.Declared);
    }
    Probe.Reject = FProbe::EReject::None;
    const auto FailRecording = [&]
    {
        Readback.Reject = FCountProbe::EReject::Recording;
        const auto Failed = Submit();
        EXPECT(!Renderer.GetRDG()->WaitForSubmissions() && Failed.GetStatus() == ERDGSubmitStatus::Failed);
        EXPECT(Failed.GetFailure().Stage == ERDGFailureStage::Recording);
        EXPECT(Failed.GetSubmitResult().Status == ERHISubmitStatus::NotSubmitted);
        Readback.Reject = FCountProbe::EReject::None;
    };
    FailRecording();
    EXPECT(Device.GetCounters().Readbacks == BeforeAbort.Readbacks
        && Device.GetCounters().BlockingUploads == BeforeAbort.BlockingUploads);

    // Main VSM checks both halves. The two HDR captures probe the right
    // half, one with live CSM and the other with no shadows for reference.
    const auto Pixels = [&](std::size_t Slot, bool LitLeft, bool LitRight)
    {
        Run.Read(Slot);
        const auto GreenAt = [&](unsigned X)
        {
            return std::to_integer<unsigned>(Run.Pixels[4 * (Side / 2 * Side + X) + 1]);
        };
        const auto LeftGreen = GreenAt(Side / 2 - 12), RightGreen = GreenAt(Side / 2 + 12);
        EXPECT((LitLeft ? LeftGreen > 4 : LeftGreen == 0) && (LitRight ? RightGreen > 4 : RightGreen == 0));
        const auto Pair = Readback.ReadCaptures(Device);
        EXPECT(Pair[1][1] > 0 && Pair[1][1] <= 0x3c00);
        EXPECT(LitRight ? Pair[0] == Pair[1] : Pair[0][1] == 0);
    };
    std::array<std::uint64_t, 5> Keys{};
    for (unsigned Version : {0u, 1u, 2u, 3u, 4u, 0u})
    {
        Source.Active = &Source.Versions[Version];
        for (unsigned Repeat = 0; Repeat < 2; ++Repeat)
        {
            const auto Before = Device.GetCounters();
            const auto G = Submit();
            EXPECT(Renderer.WaitForSubmissions() && G.GetStatus() == ERDGSubmitStatus::Accepted);
            EXPECT(Device.GetCounters().Readbacks == Before.Readbacks
                && Device.GetCounters().BlockingUploads == Before.BlockingUploads);
            if (Keys[Version]) EXPECT(Source.Revision == Keys[Version]);
            else
            {
                EXPECT(std::ranges::find(Keys, Source.Revision) == Keys.end());
                Keys[Version] = Source.Revision;
            }
            Pixels(G.Slot, Version == 0 || Version == 2 || Version == 4, Version == 1 || Version == 2 || Version == 4);
            FSnapshot Feedback;
            EXPECT(Device.ReadbackBuffer(Probe.Readback, std::as_writable_bytes(std::span(&Feedback, 1))));
            EXPECT(Feedback.Published() == 4 && Feedback.Counts[1] == 4);
            EXPECT(Feedback.Counts[2] == (Repeat ? 4u : 0u) && Feedback.Counts[3] == (Repeat ? 0u : 4u));
        }
    }

    // Recording a flipped opacity mask fails after an accepted graph.
    // Neither the VSM baseline nor either capture may inherit that version.
    {
        Source.Active = &Source.Versions[1];
        FailRecording();
        Source.Active = &Source.Versions[0];
        const auto Retry = Submit();
        EXPECT(Renderer.WaitForSubmissions() && Retry.GetStatus() == ERDGSubmitStatus::Accepted);
        Pixels(Retry.Slot, true, false);
        FSnapshot Feedback;
        EXPECT(Device.ReadbackBuffer(Probe.Readback, std::as_writable_bytes(std::span(&Feedback, 1))));
        EXPECT(Feedback.Published() == 4 && Feedback.Counts[2] == 4 && !Feedback.Counts[3]);
    }

    // Keep providers, caster revision and geometry identical while changing
    // only the sampled time. Reject stale pages, reuse unchanged samples.
    Source.Active = &Source.Versions[5];
    for (const unsigned Step : {0u,1u,2u,0u,3u})
    {
        if (Step == 3u) Source.Active = &Source.Versions[6];
        Source.MaterialTime = static_cast<float>(Step);
        for (unsigned Repeat = 0; Repeat < 2; ++Repeat)
        {
            const auto Before = Device.GetCounters();
            const auto G = Submit();
            EXPECT(Renderer.WaitForSubmissions() && G.GetStatus() == ERDGSubmitStatus::Accepted);
            EXPECT(Device.GetCounters().Readbacks == Before.Readbacks
                && Device.GetCounters().BlockingUploads == Before.BlockingUploads);
            Pixels(G.Slot, Step != 1u, Step == 1u || Step == 2u);
            FSnapshot Feedback;
            EXPECT(Device.ReadbackBuffer(Probe.Readback, std::as_writable_bytes(std::span(&Feedback, 1))));
            EXPECT(Feedback.Published() == 4 && Feedback.Counts[2] == (Repeat ? 4u : 0u)
                && Feedback.Counts[3] == (Repeat ? 0u : 4u));
        }
    }
    // Swap live packets without moving the camera. A hidden caster still
    // masks the right half, and a disabled displacement never disables
    // time-dependent coverage. No draws must clear previously cached depth.
    struct FIntentStep { unsigned Version, Time, Hits; bool LeftLit, RightLit; };
    for (const auto Step : std::array{
        FIntentStep{5,1,0,false,true}, FIntentStep{8,1,0,true,false}, FIntentStep{8,1,4,true,false},
        FIntentStep{8,2,0,true,true}, FIntentStep{8,1,0,true,false}, FIntentStep{9,1,0,true,true},
        FIntentStep{9,1,4,true,true}, FIntentStep{10,1,0,true,false}, FIntentStep{10,2,4,true,false},
        FIntentStep{18,1,0,true,false}, FIntentStep{18,2,0,true,true}, FIntentStep{18,1,0,true,false},
        FIntentStep{19,3,0,false,false}, FIntentStep{19,0,0,true,true},
        FIntentStep{5,1,0,false,true}})
    {
        Source.Active = &Source.Versions[Step.Version];
        Source.MaterialTime = static_cast<float>(Step.Time);
        const auto G = Submit();
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus() == ERDGSubmitStatus::Accepted);
        Pixels(G.Slot, Step.LeftLit, Step.RightLit);
        FSnapshot Feedback;
        EXPECT(Device.ReadbackBuffer(Probe.Readback, std::as_writable_bytes(std::span(&Feedback, 1))));
        EXPECT(Feedback.Published() == 4 && Feedback.Counts[2] == Step.Hits && Feedback.Counts[3] == 4u - Step.Hits);
        if (Step.Version == 9) EXPECT(Feedback.Counts[0] == 0);
    }
    // A small animated caster intersects exactly one of four requested
    // pages. Stopping time must let that page return to the cache too.
    Source.Active = &Source.Versions[7];
    for (const unsigned Step : {0u,1u,2u,3u})
    {
        const bool Visible = Step == 1u || Step == 2u;
        Source.MaterialTime = Visible ? 1.f : 0.f;
        const auto G = Submit();
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus() == ERDGSubmitStatus::Accepted);
        // Submission acceptance does not retire the GPU copy to Probe.
        // The synchronous color capture completes after all graph commands.
        Run.Read(G.Slot);
        FSnapshot Feedback;
        EXPECT(Device.ReadbackBuffer(Probe.Readback, std::as_writable_bytes(std::span(&Feedback, 1))));
        const unsigned Expected = Step == 0 ? 4u : Step == 2 ? 0u : 1u;
        std::printf("GPUDriven local silhouette step=%u pages=%u/4 dirty=%u/%u hits=%u/%u draws=%u\n",
            Step, Feedback.Published(), Feedback.Counts[3], Expected, Feedback.Counts[2], 4u - Expected,
            Feedback.Counts[0]);
        EXPECT(Feedback.Published() == 4 && Feedback.Counts[3] == Expected
            && Feedback.Counts[2] == 4u - Expected);
        unsigned Dark = 0;
        for (const auto Y : {Side / 2 + 12u, Side / 2 - 12u})
            if (std::to_integer<unsigned>(Run.Pixels[(Y * Side + Side / 2 - 12u) * 4 + 1]) == 0) ++Dark;
        EXPECT(Dark == unsigned(Visible));
    }

    // Each transition is consumed once, only from its accepted source.
    // Count both page hits and actual occluded pixels on the receiver.
    struct FEdit { unsigned Version, Dirty, Left, Right; };
    for (auto Step : std::array{
        FEdit{11,4,1,0}, FEdit{12,0,1,0}, FEdit{13,1,0,0}, FEdit{13,0,0,0},
        FEdit{14,1,1,0}, FEdit{15,1,0,0}, FEdit{16,1,1,0}, FEdit{17,2,0,1},
        FEdit{17,0,0,1}, FEdit{11,4,1,0}, FEdit{15,4,0,0}})
    {
        Source.Active = &Source.Versions[Step.Version];
        const auto G = Submit();
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus() == ERDGSubmitStatus::Accepted);
        Run.Read(G.Slot);
        FSnapshot Feedback;
        EXPECT(Device.ReadbackBuffer(Probe.Readback, std::as_writable_bytes(std::span(&Feedback, 1))));
        const auto Dark = [&](unsigned X)
        {
            unsigned N = 0;
            for (const auto Y : {Side/2 + 12u, Side/2 - 12u})
                N += std::to_integer<unsigned>(Run.Pixels[(Y*Side + X)*4 + 1]) == 0;
            return N;
        };
        const auto LeftDark = Dark(Side/2 - 12u), RightDark = Dark(Side/2 + 12u);
        std::printf("GPUDriven caster version=%u dirty=%u/%u hits=%u left=%u right=%u\n",
            Step.Version, Feedback.Counts[3], Step.Dirty, Feedback.Counts[2], LeftDark, RightDark);
        EXPECT(Feedback.Published() == 4 && Feedback.Counts[3] == Step.Dirty
            && Feedback.Counts[2] == 4u - Step.Dirty && LeftDark == Step.Left && RightDark == Step.Right);
    }

    // Include both GPU probes to keep all three views live. There are no
    // host reads, explicit waits or rebuilt caster packets inside the batch.
    const auto Measure = [&](bool Animated)
    {
        Source.Active = &Source.Versions[Animated ? 5 : 0];
        const auto Enqueue = [&](unsigned I)
        {
            // Drive both packets with a moving clock. The unprogrammed one
            // should ignore it and remain eligible for normal page reuse.
            Source.MaterialTime = static_cast<float>((I + 1u) % 2u);
            return Submit();
        };
        constexpr unsigned Warmup = 144, Frames = 96;
        for (unsigned I = 0; I < Warmup; ++I) Enqueue(I);
        EXPECT(Renderer.WaitForSubmissions());
        FRHIResourceInspectStats Before{}, After{};
        Device.GetResourceInspectStats(Before);
        const auto First = Renderer.GetRDG()->GetTransientStats();
        const auto Counters = Device.GetCounters();
        std::array<FRDGExecution, Frames> Graphs;
        const auto Start = std::chrono::steady_clock::now();
        for (unsigned I = 0; I < Frames; ++I) Graphs[I] = Enqueue(I);
        EXPECT(Renderer.WaitForSubmissions());
        const auto Us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - Start).count() / Frames;
        Device.GetResourceInspectStats(After);
        const auto* Mode = Animated ? "animated-shadows" : "snapshot-shadows";
        Run.CheckSteady(Mode, Before, After, First, Renderer.GetRDG()->GetTransientStats(), Counters, Graphs);
        Pixels(Graphs.back().Slot, true, false);
        EXPECT(!Device.GetCounters().ValidationErrors && !Device.GetCounters().ValidationWarnings);
        std::printf("GPUDriven %s views=3 versions=8 warmup=%u graphs=%u cpu_submit_avg_us=%.2f\n",
            Mode, Warmup, Frames, Us);
    };
    Measure(false);
    Measure(true);
}
