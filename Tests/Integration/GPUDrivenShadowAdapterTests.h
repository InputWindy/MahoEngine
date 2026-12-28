// Copyright (c) 2026 Maho Engine contributors.
// Included inside LiveShadowTest. The three cameras consume one scene.
#pragma once

// Positive X is textured on the caster. Shift it across the receiver,
// dissolve it, then recover the same pattern from a constant-hole row.
FMaterialSilhouettes TestSilhouettes()
{
    FMaterialSilhouettes Table;
    EXPECT(Table.Add({"offset.x = time == 1.0 ? -0.36 : 0.0;",
        "if (time == 2.0) alpha = 0.0; if (time == 3.0) alpha = step(0.5,uv0.x);", .36f}) == 1);
    EXPECT(Table.Add({{}, "if (time == 0.0) alpha = 0.0;", 0.f}) == 2);
    return Table;
}

struct FSnapshotShadows final : IRenderFeature
{
    struct FVersion
    {
        std::unique_ptr<Sh::ICascadeCasters> Cascaded;
        std::unique_ptr<Sh::IVirtualCasters> Virtual;
    };

    std::array<FVersion, 8> Versions;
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

void CheckSnapshotShadows(FRun& Run, FProbe& Probe, const std::vector<FSurface>& Surfaces)
{
    auto& Renderer = Run.Assets.Renderer;
    auto& Device = Run.Assets.Device;
    FSnapshotShadows Source;
    const auto BeforeBuild = Device.GetCounters();
    const auto Build = [&](unsigned Index, const std::vector<FSurface>& Rows,
                           std::uint32_t Mask = Leaf | Glass | Distant)
    {
        auto& V = Source.Versions[Index];
        const FShadowScene Input{*Run.View.Scene, Rows, Mask};
        std::string Error;
        V.Cascaded = CreateCascadeCasters(Device.ResourceAccess(), Input, Error);
        if (!V.Cascaded) std::fprintf(stderr, "Snapshot CSM: %s\n", Error.c_str());
        EXPECT(V.Cascaded && Error.empty());
        V.Virtual = CreateVirtualCasters(Device.ResourceAccess(), Input, Error);
        if (!V.Virtual) std::fprintf(stderr, "Snapshot VSM: %s\n", Error.c_str());
        EXPECT(V.Virtual && Error.empty());
    };
    {
        // Replace just the caster material. The immutable Gameplay packet, its
        // revision, visibility mask, view and all receiver data stay unchanged.
        auto Rows = Surfaces;
        Build(0, Rows);
        Rows[0].Program.Silhouette = TestSilhouettes().Programs.front();
        Rows[2].Program.Silhouette = TestSilhouettes().Programs.back();
        Rows[2].Blend = ESurfaceBlend::Masked;
        Build(5, Rows, Leaf);
        Build(7, Rows, Patch);
        Rows[2] = Surfaces[2];
        Rows[0].Program.Silhouette = {};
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
        Rows[2].Program.Silhouette = TestSilhouettes().Programs.back();
        Rows[2].Blend = ESurfaceBlend::Masked;
        Build(6, Rows, Leaf);
        Rows[2] = Surfaces[2];
        Rows[0].Program.Silhouette = {};
        Rows[0].Color.W = Rows[0].AlphaCutoff;
        Build(3, Rows);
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
    }
    const auto Submit = [&]
    {
        const auto G = Run.Enqueue(Receiver, 1, 0);
        Source.Active->Cascaded->Observe(G);
        Source.Active->Virtual->Observe(G);
        return G;
    };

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
    Readback.Reject = FCountProbe::EReject::Recording;
    const auto Failed = Submit();
    EXPECT(!Renderer.GetRDG()->WaitForSubmissions() && Failed.GetStatus() == ERDGSubmitStatus::Failed);
    EXPECT(Failed.GetFailure().Stage == ERDGFailureStage::Recording && !Source.Map->Observe(Failed));
    Readback.Reject = FCountProbe::EReject::None;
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
            EXPECT(Source.Map->Observe(G));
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
            EXPECT(Source.Map->Observe(G));
            EXPECT(Device.GetCounters().Readbacks == Before.Readbacks
                && Device.GetCounters().BlockingUploads == Before.BlockingUploads);
            Pixels(G.Slot, Step != 1u, Step == 1u || Step == 2u);
            FSnapshot Feedback;
            EXPECT(Device.ReadbackBuffer(Probe.Readback, std::as_writable_bytes(std::span(&Feedback, 1))));
            EXPECT(Feedback.Published() == 4 && Feedback.Counts[2] == (Repeat ? 4u : 0u)
                && Feedback.Counts[3] == (Repeat ? 0u : 4u));
        }
    }
    // A small animated caster intersects exactly one of four requested
    // pages. Stopping time must let that page return to the cache too.
    Source.Active = &Source.Versions[7];
    for (const unsigned Step : {0u,1u,2u,3u})
    {
        const bool Visible = Step == 1u || Step == 2u;
        Source.MaterialTime = Visible ? 1.f : 0.f;
        const auto G = Submit();
        EXPECT(Renderer.WaitForSubmissions() && Source.Map->Observe(G));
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
            const auto G = Submit();
            (void)Source.Map->Observe(G);
            return G;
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
