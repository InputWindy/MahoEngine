// Copyright (c) 2026 Maho Engine contributors.
#pragma once

void TestWeightedOIT(FRun& Run)
{
    namespace Tr = Maho::Translucency;
    using FOITGeometry = TGeometryRenderFeature<TGeometryTraits<Tr::FWeightedOITTraits>>;
    using FSelectionStage = TVisibilityRenderFeature<TVisibilityTraits<true, true, false>>;
    using FResolveStage = TMaterialResolveRenderFeature<TMaterialResolveTraits<true, false>>;
    using FOIT = Tr::TRenderFeature<Tr::FWeightedOITTraits>;
    using FAlpha = Tr::TRenderFeature<Tr::FAlphaTraits>;
    static_assert(FRenderer::SupportsPipeline<FOITGeometry, FSelectionStage, FResolveStage, FOIT>());
    static_assert(!FRenderer::SupportsPipeline<FOITGeometry, FOIT>());
    static_assert(!FRenderer::SupportsPipeline<FOITGeometry, FSelectionStage, FResolveStage>());
    static_assert(!FRenderer::SupportsPipeline<FOITGeometry, FSelectionStage, FResolveStage, FAlpha>());
    static_assert(!FRenderer::SupportsPipeline<FOITGeometry, FSelectionStage, FResolveStage, FOIT, FOIT>());

    auto& Renderer = Run.Assets.Renderer;
    auto& Device = Run.Assets.Device;
    auto Caps = Renderer.GetResolvedCaps();
    EXPECT(CheckRenderRequirements(Tr::FWeightedOITTraits::Requirements, Caps));
    Caps.Raw.MaxColorAttachments = 1;
    EXPECT(!CheckRenderRequirements(Tr::FWeightedOITTraits::Requirements, Caps));
    EXPECT(CheckRenderRequirements(Tr::FAlphaTraits::Requirements, Caps));

    std::vector<FSurface> Surfaces{
        {Left, {1,0,0,.5f}}, {Right, {0,1,0,.5f}}, {Override, {0,0,1,1}},
        {Coarse, {1,1,1,0}}, {Ground, {1,1,1,1}}
    };
    for (auto& Surface : Surfaces)
    {
        Surface.Model = ESurfaceModel::Unlit;
        if (Surface.Material != Override) Surface.Blend = ESurfaceBlend::Translucent;
    }
    FOITGeometry Geometry(std::move(Surfaces));
    FOIT Blend;
    struct FCorrupt final : IRenderFeature
    {
        unsigned Mode = 0;
        bool Entered = false;
        std::optional<Tr::FPass> Mismatch;
        std::string_view GetName() const noexcept override { return "Test.CorruptOIT"; }
        std::int32_t GetOrder() const noexcept override { return 380; }
        void OnRecord(const FRenderFrameContext& Ctx) override
        {
            auto* Request = Ctx.Blackboard->Find<Tr::FRequest>();
            if (!Request) return Ctx.RequestAbort();
            Entered = true;
            if (Mode == 1) Request->Pass = Tr::FAlphaTraits::MaterialPass();
            if (Mode == 2) Request->GraphId = 0;
            if (Mode == 3) Ctx.Blackboard->Emplace<Tr::FOutput>();
            if (Mode == 4) Request->Pass = nullptr;
            if (Mode == 5 || Mode == 6)
            {
                if (!Request->Pass) return Ctx.RequestAbort();
                Mismatch = *Request->Pass;
                if (Mode == 5) Mismatch->ColorTargets = 1;
                else Mismatch->Layout = typeid(Tr::FAlphaTraits);
                Request->Pass = &*Mismatch;
            }
        }
    } Corrupt;
    struct FInspect final : IRenderFeature
    {
        Tr::FOutput Stats{};
        FSceneUploadStats Upload{};
        std::string_view GetName() const noexcept override { return "Test.InspectOIT"; }
        std::int32_t GetOrder() const noexcept override { return 430; }
        void OnRecord(const FRenderFrameContext& Ctx) override
        {
            const auto* Output = Ctx.Blackboard->Find<Tr::FOutput>();
            const auto* Scene = Ctx.Blackboard->Find<GPUDriven::FOutput>();
            if (!Output || !Scene || Output->Sorted
                || Scene->TranslucentCount.IsValid() != bool(Output->Composites)) return Ctx.RequestAbort();
            Stats = *Output;
            Upload = Scene->Uploads;
        }
    } Inspect;
    struct FAttached
    {
        FRenderer& Renderer;
        std::array<IRenderFeature*,4> Stages{};
        std::size_t Count = 0;
        void Add(IRenderFeature& Stage)
        {
            EXPECT(Count < Stages.size() && Renderer.AttachExternalFeature(&Stage));
            Stages[Count++] = &Stage;
        }
        bool Release() noexcept
        {
            while (Count)
            {
                if (!Renderer.DetachExternalFeature(Stages[Count-1])) return false;
                --Count;
            }
            return true;
        }
        ~FAttached() { if (!Release()) Renderer.Shutdown(); }
    } Attached{Renderer};
    Attached.Add(Geometry);
    Attached.Add(Blend);
    Attached.Add(Corrupt);
    Attached.Add(Inspect);
    FRun::FScopedObserver Observer{Run, Geometry};
    WaitForPrograms(Geometry, *Renderer.GetMaterial());
    Run.ShadowInput.Reset();

    const auto Base = BuildScene(EScene::All);
    auto& View = Run.View;
    View = {};
    const auto Layers = [&](float Z, bool Reversed, unsigned Background, unsigned Foreground)
    {
        auto Scene = std::make_shared<FScene>(*Base);
        std::erase_if(Scene->Candidates, [](const FCandidate& C)
        {
            return C.VisibilityMask != Static && C.VisibilityMask != Dynamic;
        });
        Scene->Batches.assign(1, FBatch{});
        Scene->Batches[0].Count = static_cast<std::uint32_t>(Scene->Candidates.size());
        for (auto& C : Scene->Candidates)
        {
            C.Batch = 0;
            if (C.VisibilityMask == Static) C.Draw.MaterialIndex = Background;
            else
            {
                C.Draw.MaterialIndex = Foreground;
                Scene->Objects[C.Draw.ObjectIndex].World[14] = Z;
                C.Center[2] = Z;
            }
        }
        if (Reversed) std::ranges::reverse(Scene->Candidates);
        return Scene;
    };
    const auto Read = [&](unsigned Mask)
    {
        const auto Result = Run.Enqueue(Mask, 1, 0);
        EXPECT(Renderer.WaitForSubmissions() && Result.GetStatus() == ERDGSubmitStatus::Accepted);
        Run.Read(Result.Slot);
        FPixel Pixel{};
        std::memcpy(Pixel.data(), Run.Pixels.data() + (Side/2*Side + unsigned(.41f*Side))*4, 4);
        return Pixel;
    };
    View.Scene = Layers(.5f, false, 0, 1);
    for (unsigned Mode = 1; Mode <= 6; ++Mode)
    {
        Corrupt.Mode = Mode;
        Corrupt.Entered = false;
        const auto Number = Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(Number).Frame == Number);
        EXPECT(!Renderer.RenderFrame(Run.Tasks, {.UserFrameData = &View}));
        EXPECT(Corrupt.Entered);
        EXPECT(!Renderer.GetBlackboard().Find<Tr::FRequest>() && !Renderer.GetBlackboard().Find<Tr::FOutput>());
    }
    Corrupt.Mode = 0;
    // Equal opacity at equal depth gives 3/4 coverage, split evenly.
    const auto Tie = Read(Static|Dynamic);
    EXPECT(Tie[0] == 96 && Tie[1] == 96 && !Tie[2] && Tie[3] == 191);
    EXPECT(Inspect.Stats.DrawRuns == 1 && Inspect.Stats.Composites == 1);
    EXPECT(Read(Skin) == Clear && !Inspect.Stats.Composites && !Inspect.Stats.Candidates);
    for (float Depth : {.2f, .5f, .8f})
    {
        View.Scene = Layers(Depth, false, 0, 1);
        const auto Mixed = Read(Static|Dynamic);
        View.Scene = Layers(Depth, true, 0, 1);
        EXPECT(Read(Static|Dynamic) == Mixed);
        EXPECT(!Mixed[2] && Mixed[3] == 191);
        EXPECT(Mixed[0]+Mixed[1] >= 190 && Mixed[0]+Mixed[1] <= 192);
        if (Depth == .5f) EXPECT(Mixed == Tie);
        if (Depth > .5f) EXPECT(Mixed[1] > Mixed[0]);
        if (Depth < .5f) EXPECT(Mixed[1] < Mixed[0]);
    }
    View.Scene = Layers(.2f, false, 2, 1);
    EXPECT(Read(Static|Dynamic) == Blue); // depth rejection
    View.Scene = Layers(.8f, false, 2, 1);
    const auto Single = Read(Static|Dynamic);
    EXPECT(!Single[0] && Single[1] >= 127 && Single[1] <= 128 && Single[2] >= 127 && Single[2] <= 128);
    View.Scene = Layers(.8f, true, 2, 3);
    EXPECT(Read(Static|Dynamic) == Blue); // zero opacity
    View.Scene = Layers(.8f, true, 2, 4);
    EXPECT((Read(Static|Dynamic) == FPixel{255,255,255,255})); // unit opacity

    // Many small draws, two slots in flight. No per-view CPU order upload,
    // buffer churn, blocking transfer or GPU progress probe in the hot path.
    auto Grid = std::make_shared<FScene>(*BuildScene(EScene::Grid));
    for (auto& C : Grid->Candidates) C.Draw.MaterialIndex = 0;
    View.Scene = std::move(Grid);
    constexpr unsigned Warmup = 72, Frames = 48;
    for (unsigned I = 0; I < Warmup; ++I) Run.Enqueue(Instances, 1, 0);
    EXPECT(Renderer.WaitForSubmissions());
    FRHIResourceInspectStats Before{}, After{};
    Device.GetResourceInspectStats(Before);
    const auto Counters = Device.GetCounters();
    const auto Initial = Renderer.GetRDG()->GetTransientStats();
    std::array<FRDGExecution, Frames> Submitted;
    std::array<double, Frames> DriverUs{};
    using Clock = std::chrono::steady_clock;
    double DrawMs = 0, ResolveMs = 0;
    unsigned DrawSamples = 0, ResolveSamples = 0;
    for (unsigned I = 0; I < Frames; ++I)
    {
        const auto Start = Clock::now();
        Submitted[I] = Run.Enqueue(Instances, 1, 0);
        DriverUs[I] = std::chrono::duration<double, std::micro>(Clock::now()-Start).count();
        EXPECT(!Inspect.Stats.Sorted && Inspect.Stats.Candidates == GridSize*3 && Inspect.Stats.DrawRuns == 1);
        EXPECT(!Inspect.Upload.ResidentUploadBytes && !Inspect.Upload.ResidentBuffersCreated);
        for (const auto& S : Renderer.GetLastGpuTimings())
        {
            if (S.GraphId < Submitted.front().GraphId) continue;
            if (S.PassName == Tr::FWeightedOITTraits::Name) { DrawMs += S.DurationMs; ++DrawSamples; }
            if (S.PassName == "OIT.Composite") { ResolveMs += S.DurationMs; ++ResolveSamples; }
        }
    }
    EXPECT(Renderer.WaitForSubmissions());
    Device.GetResourceInspectStats(After);
    Run.CheckSteady("OIT", Before, After, Initial, Renderer.GetRDG()->GetTransientStats(), Counters, Submitted);
    std::ranges::sort(DriverUs);
    std::printf("GPUDriven OIT candidates=%zu frames=%u warmup=%u sorted=0 runs=1 advance_render_p50_us=%.2f "
        "advance_render_p95_us=%.2f draw_samples=%u gpu_draw_avg_us=%.2f resolve_samples=%u gpu_resolve_avg_us=%.2f\n",
        View.Scene->Candidates.size(), Frames, Warmup, DriverUs[Frames/2], DriverUs[Frames*95/100],
        DrawSamples, DrawSamples ? DrawMs * 1000 / DrawSamples : 0.,
        ResolveSamples, ResolveSamples ? ResolveMs * 1000 / ResolveSamples : 0.);
    Run.Read(Submitted.back().Slot);
    for (std::size_t I = 0; I < Run.Pixels.size(); I += 4)
    {
        const auto R = std::to_integer<unsigned>(Run.Pixels[I]);
        EXPECT(R >= 127 && R <= 128 && Run.Pixels[I+1] == std::byte{} && Run.Pixels[I+2] == std::byte{});
    }
    View = {};
    EXPECT(Attached.Release() && Geometry.WasReleased());
}
