// Copyright (c) 2026 Maho Engine contributors.
// Included in GPUDrivenTests.cpp after FRun. Count and pixel probes are
// downstream tests only. Production visibility never reads back a counter.
#pragma once

void TestVisibilityRows(const FRenderContext& Context)
{
    // Two selection tags, but a sparse five-word remap. No graph may index
    // this attachment with only the tags, a shorter slot table or a new scene.
    FMaterialSilhouettes Table;
    EXPECT(Table.Add({"offset.x = time;", {}, .125f}) == 1);
    const std::array Source{FVisibilityMaterialRow{4,1}, FVisibilityMaterialRow{1,0}};
    auto Rows = Source;
    auto Caps = *Context.Caps;
    auto Ctx = Context;
    Ctx.Caps = &Caps;
    std::string Error;
    const auto Reject = [&]
    {
        Error.clear();
        EXPECT(!CompileVisibilityMaterials(Ctx, Table, Rows, Error) && !Error.empty());
    };
    Rows[0].Slot |= 1u << 30;
    Reject();
    Rows[0].Slot = Context.Material->GetStats().InstanceCapacity;
    Reject();
    Rows[0].Slot = Rows[1].Slot;
    Reject();
    Rows = Source;
    Rows[0].Program = 2;
    Reject();
    Rows = Source;
    Rows[0].ResolveProgram = 2;
    Reject();
    Rows[0].ResolveProgram = UINT32_MAX;
    Reject();
    Rows = Source;
    Rows[0].ResolveProgram = Rows[1].ResolveProgram = 1;
    Reject();
    Rows[0].Program = 0;
    Rows[1].Slot = Rows[0].Slot;
    Rows[1].ResolveProgram = 0;
    Reject();
    Rows = Source;
    Table.Programs.front().Coverage = "alpha *= 0.5;";
    Reject();
    Table.Programs.front().Coverage.clear();
    Caps.Raw.MaxStorageBufferRange = 27;
    Reject();

    Error.clear();
    auto Programs = CompileVisibilityMaterials(Context, Table, Rows, Error);
    EXPECT(Programs);
    Rows = {};
    Table.Programs.clear();
    const auto Layout = VisibilityRowLayout(*Programs);
    const std::array Expected{0u,0u,0u,0u,1u};
    EXPECT(std::ranges::equal(Layout.ProgramRemap, Expected));
    EXPECT(Layout.Fits(2,28,5) && !Layout.Fits(2,8,5) && !Layout.Fits(2,27,5)
        && !Layout.Fits(2,28,4) && !Layout.Fits(3,28,5));
    // Program 1 spans two separated physical slots. Slot 6 is direct-only.
    std::array Mixed{FVisibilityMaterialRow{7,0,{},{},1}, FVisibilityMaterialRow{3,0,{},{},0},
        FVisibilityMaterialRow{6,0,{},{},UINT32_MAX}, FVisibilityMaterialRow{1,0,{},{},1}};
    Caps.Raw.MaxStorageBufferRange = 39;
    EXPECT(!CompileVisibilityMaterials(Ctx, Table, Mixed, Error));
    Programs = CompileVisibilityMaterials(Context, Table, Mixed, Error);
    EXPECT(Programs);
    const auto Split = VisibilityRowLayout(*Programs);
    const std::array Groups{3u,1u,7u,0u,1u,3u};
    EXPECT(std::ranges::equal(Split.ProgramRemap, Groups) && Split.Fits(4,40,8)
        && !Split.Fits(4,39,8) && !Split.Fits(4,40,7));
    for (auto& Row : Mixed) Row.ResolveProgram = UINT32_MAX;
    Programs = CompileVisibilityMaterials(Context, Table, Mixed, Error);
    EXPECT(Programs && VisibilityRowLayout(*Programs).ProgramRemap.empty());
}

class FVisibilityProbe final : public IRenderFeature
{
    static constexpr unsigned BinWords = 4 * 257 + 5;
    static constexpr unsigned Tiles = ((Side + 7) / 8) * ((Side + 7) / 8);
    static constexpr unsigned Words = BinWords + Tiles + 2 * Side * Side;
    static constexpr unsigned TotalWords = Words + 12 + 8;
    bool HasShade = false, HasCluster = false;
    FRHIBufferDesc Desc{TotalWords * sizeof(std::uint32_t), ERHIBufferUsage::TransferDst,
        ERHIMemoryUsage::GpuToCpu, "Test.Visibility"};
    FRHIBufferHandle Buffer{};
public:
    std::string_view GetName() const noexcept override { return "GPUDriven.TestVisibility"; }
    std::int32_t GetOrder() const noexcept override { return 602; }
    bool OnAttach(const FRenderContext& Context) override
    {
        TestVisibilityRows(Context);
        Buffer = Context.RHI->CreateBuffer(Desc);
        return Buffer.IsValid();
    }
    void OnRecord(const FRenderFrameContext& Context) override
    {
        const auto* Out = Context.Blackboard->Find<FOutput>();
        if (!Out || !Out->Visibility.Ids.IsValid()) return Context.RequestAbort();
        const auto Bins = Out->Visibility.MaterialBins;
        const auto Pairs = Out->Visibility.TileBins;
        const auto Shade = Out->Visibility.ShadeBins;
        const auto Cluster = Out->Visibility.ClusterArguments;
        HasShade = Shade.IsValid();
        HasCluster = Cluster.IsValid();
        const auto Destination = Context.Builder.ImportExternalBuffer(Desc.DebugName, Buffer, Desc,
            ERHIBufferState::TransferDst);
        if (!Context.Builder.AddPass("Test.ReadVisibility", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Bins, ERHIBufferState::TransferSrc)
                || !Pass.ReadBuffer(Pairs, ERHIBufferState::TransferSrc)
                || (Shade.IsValid() && !Pass.ReadBuffer(Shade, ERHIBufferState::TransferSrc))
                || (Cluster.IsValid() && !Pass.ReadBuffer(Cluster, ERHIBufferState::TransferSrc))
                || !Pass.WriteBuffer(Destination, ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& Ctx)
            {
                const auto Dst = Ctx.GetRHIBuffer(Destination);
                Ctx.CommandList.CopyBuffer(Ctx.GetRHIBuffer(Bins), Dst, BinWords * 4);
                Ctx.CommandList.CopyBuffer(Ctx.GetRHIBuffer(Pairs), Dst, (Words - BinWords) * 4, 0, BinWords * 4);
                if (Shade.IsValid()) Ctx.CommandList.CopyBuffer(Ctx.GetRHIBuffer(Shade), Dst, 48, 0, Words * 4);
                if (Cluster.IsValid()) Ctx.CommandList.CopyBuffer(Ctx.GetRHIBuffer(Cluster), Dst, 32, 0, (Words + 12) * 4);
            };
        }, ERDGPassFlags::NeverCull)) Context.RequestAbort();
    }

    enum class ERoute { Empty, Hardware, Software, Mixed };
    void Check(IRHI& Device, ERoute Expected, bool Full = false, bool Shade = false) const
    {
        std::vector<std::uint32_t> Data(TotalWords);
        EXPECT(Device.ReadbackBuffer(Buffer, std::as_writable_bytes(std::span(Data))));
        const auto Count = Data[1024], Pairs = Data[1025], Pixels = Data[1026], Software = Data[1027];
        const auto Quads = Data[1029];
        EXPECT(Count <= 256 && Quads <= Tiles && Pairs <= Pixels && Quads <= Pairs);
        EXPECT(Software <= Pixels && Pixels <= Side * Side);
        EXPECT(Data[1028] == 6 && Data[1030] == 0 && Data[1031] == 0 && Data[1032] == 0);
        std::uint32_t Active = 0, SeenPixels = 0, Routes = 0;
        for (unsigned I = 0; I < 256; ++I)
        {
            if (Data[I*4] > 0) ++Active;
            SeenPixels += Data[I*4];
            EXPECT(Data[I*4+1] <= 3u && bool(Data[I*4+1]) == bool(Data[I*4]));
            Routes |= Data[I*4+1];
            EXPECT(!Data[I*4+2] && !Data[I*4+3]);
        }
        EXPECT(SeenPixels == Pixels && Active == Count);
        EXPECT(Routes == ((Pixels > Software ? 1u : 0u) | (Software ? 2u : 0u)));
        std::array<bool, Tiles> Occupied{};
        for (unsigned I = 0; I < Quads; ++I)
        {
            const auto Tile = Data[BinWords+I];
            EXPECT(Tile < Tiles && !Occupied[Tile]);
            Occupied[Tile] = true;
        }
        std::vector<bool> Seen(Tiles * 256);
        std::array<unsigned,256> BinTiles{};
        std::array<unsigned,Tiles> TileCounts{};
        for (unsigned I = 0; I < Pairs; ++I)
        {
            const auto Tile = Data[BinWords+Tiles+2*I], Bin = Data[BinWords+Tiles+2*I+1];
            EXPECT(Tile < Tiles && Occupied[Tile] && Bin < 256 && Data[4*Bin] > 0);
            EXPECT(!Seen[Tile*256 + Bin]);
            Seen[Tile*256 + Bin] = true;
            ++BinTiles[Bin];
            ++TileCounts[Tile];
        }
        for (unsigned I=0; I<256; ++I)
            EXPECT(BinTiles[I] <= Data[I*4] && Data[I*4] <= 64u*BinTiles[I]);
        for (unsigned I=0; I<Tiles; ++I)
            EXPECT(bool(TileCounts[I]) == Occupied[I] && TileCounts[I] <= 64u);
        EXPECT(Shade == HasShade);
        if (HasShade)
        {
            const auto* S = Data.data() + Words;
            EXPECT(S[0] == Pixels && S[3] == Pixels && S[4] == Pixels);
            EXPECT(S[1] == S[8] && S[1] <= Pixels && bool(S[1]) == bool(Pixels));
            EXPECT(S[2] == 0 && S[5] == 0 && S[6] * 4u + S[7] == Pixels);
            // The full grid alternates distinct materials at each horizontal
            // pixel. Every 2x2 group must use the mixed-row scatter path.
            if (Full) EXPECT(!S[6] && S[7] == Pixels);
            EXPECT(S[9] == 1 && S[10] == 1 && !S[11]);
        }
        if (Expected == ERoute::Software || Expected == ERoute::Mixed) EXPECT(HasCluster);
        if (HasCluster)
        {
            const auto* A = Data.data() + Words + 12;
            EXPECT(A[0] == (A[7]+63u)/64u && A[4] == (A[3]+63u)/64u);
            EXPECT(A[1] == 1 && A[2] == 1 && A[5] == 1 && A[6] == 1);
            if (Expected == ERoute::Mixed) EXPECT(A[3] && A[7]);
            if (Expected == ERoute::Software) EXPECT(!A[3] && A[7]);
            if (Full) EXPECT(A[3] + A[7] == 2 * GridSize);
        }
        if (Full) EXPECT(Quads == Tiles && Pixels == Side * Side);
        if (Expected == ERoute::Empty) { EXPECT(!Pixels && !Quads && !Count); return; }
        EXPECT(Quads && Count && Pixels);
        if (Expected == ERoute::Hardware) EXPECT(Software == 0);
        if (Expected == ERoute::Software) EXPECT(Software == Pixels);
        if (Expected == ERoute::Mixed) EXPECT(Software > 0 && Software < Pixels);
    }
    void OnDetach(const FRenderContext& Context) noexcept override
    {
        Context.RHI->DestroyBuffer(Buffer);
        Buffer = {};
    }
    void OnDeviceFault() noexcept override { Buffer = {}; }
};

void MeasureVisibility(FRun& Run, const char* Mode)
{
    using Clock = std::chrono::steady_clock;
    auto& Renderer = Run.Assets.Renderer;
    auto& Device = Run.Assets.Device;
    constexpr unsigned Warmup = 72, Graphs = 64;
    constexpr std::array Offsets{0.f, -1.f, 1.f, 0.f};
    for (unsigned I = 0; I < Warmup; ++I)
        Run.Enqueue(Instances, 1, Offsets[I % Offsets.size()]);
    EXPECT(Renderer.WaitForSubmissions());

    FRHIResourceInspectStats Before{}, After{};
    Device.GetResourceInspectStats(Before);
    const auto Counters = Device.GetCounters();
    const auto Initial = Renderer.GetRDG()->GetTransientStats();
    std::array<FRDGExecution, Graphs> Submitted;
    std::array<double, Graphs> DriverUs{};
    struct FTiming
    {
        std::string_view Name;
        double TotalMs = 0;
        std::uint64_t Last = 0;
        unsigned Samples = 0;
        std::string AverageUs() const
        {
            if (!Samples) return "n/a";
            char Text[64]{};
            std::snprintf(Text,sizeof(Text),"%.2f",TotalMs * 1000.0 / Samples);
            return Text;
        }
    };
    std::array Times{FTiming{"GPUDriven.VisBuffer"}, FTiming{"GPUDriven.SwRaster"},
                     FTiming{"GPUDriven.MaterialClassify"}, FTiming{"GPUDriven.VisResolve"}};
    for (unsigned I = 0; I < Graphs; ++I)
    {
        const auto Call = Clock::now();
        Submitted[I] = Run.Enqueue(Instances, 1, Offsets[I % Offsets.size()]);
        DriverUs[I] = std::chrono::duration<double, std::micro>(Clock::now() - Call).count();
        for (const auto& Sample : Renderer.GetLastGpuTimings())
        {
            if (Sample.GraphId < Submitted.front().GraphId) continue;
            for (auto& Timing : Times)
            {
                if (Sample.PassName != Timing.Name || Sample.GraphId <= Timing.Last) continue;
                Timing.TotalMs += Sample.DurationMs;
                Timing.Last = Sample.GraphId;
                ++Timing.Samples;
            }
        }
    }
    EXPECT(Renderer.WaitForSubmissions());
    const auto Final = Renderer.GetRDG()->GetTransientStats();
    Device.GetResourceInspectStats(After);
    std::ranges::sort(DriverUs);
    std::printf("GPUDriven mode=%s warmup=%u graphs=%u candidates=%zu advance_render_p50_us=%.2f "
        "advance_render_p95_us=%.2f gpu_samples=%u/%u/%u/%u hw_us=%s sw_us=%s classify_us=%s resolve_us=%s\n",
        Mode, Warmup, Graphs, Run.View.Scene->Candidates.size(), DriverUs[Graphs/2], DriverUs[Graphs*95/100],
        Times[0].Samples, Times[1].Samples, Times[2].Samples, Times[3].Samples,
        Times[0].AverageUs().c_str(), Times[1].AverageUs().c_str(),
        Times[2].AverageUs().c_str(), Times[3].AverageUs().c_str());
    Run.CheckSteady(Mode, Before, After, Initial, Final, Counters, Submitted);
    Run.Read(Submitted.back().Slot);
    Run.CheckGrid(0);
    EXPECT(Device.GetCounters().ValidationErrors == 0);
}

void TestVisibility(FRun& Run)
{
    using ERoute = FVisibilityProbe::ERoute;
    auto& Renderer = Run.Assets.Renderer;
    auto& Device = Run.Assets.Device;
    auto Previous = Run.View;
    FVisibility Options;
    Run.View.Visibility = &Options;
    Run.View.Scene = BuildScene(EScene::All);
    Run.View.Heights = {&Run.Assets.HeightImage, 1};
    FVisibilityProbe Probe;
    EXPECT(Renderer.AttachExternalFeature(&Probe));
    try
    {
        const auto Reject = [&]
        {
            const auto Number = Run.Tasks.Frame() + 1;
            EXPECT(Run.Tasks.Advance(Number).Frame == Number);
            EXPECT(!Renderer.RenderFrame(Run.Tasks, {.UserFrameData = &Run.View}));
        };
        Options.SoftwareExtent = 65;
        Reject();
        Options.SoftwareExtent = 0;
        Run.Draw(Static, {2});
        Probe.Check(Device, ERoute::Hardware);
        Run.Pixel(-.18f, Red);
        Run.Pixel(.18f, Green);
        const auto Hardware = Run.Pixels;
        Options.bShadeBinning = true;
        Run.Draw(Static, {2});
        Probe.Check(Device, ERoute::Hardware, false, true);
        EXPECT(Hardware == Run.Pixels);
        Run.Draw(Static, {}, 1, 3);
        Probe.Check(Device, ERoute::Empty, false, true);
        Run.Pixel(0, Clear);
        // A lit view exercises deferred compact points and the original
        // fragment path on identical geometry. Keep the background visible
        // and check every output byte, including both edges of the silhouette.
        FLighting Light;
        Light.Camera = {.18f,0,1.5f};
        Light.SkySH[0] = {1,1,1};
        Run.View.Lighting = &Light;
        Run.View.Sun = {0,0,1,0};
        Options.bShadeBinning = false;
        Run.Draw(Static, {2});
        Probe.Check(Device, ERoute::Hardware);
        const auto LitTiles = Run.Pixels;
        EXPECT(std::to_integer<int>(LitTiles[(Side/2*Side + unsigned(.59f*Side))*4+1]) > 0);
        Options.bShadeBinning = true;
        Run.Draw(Static, {2});
        Probe.Check(Device, ERoute::Hardware, false, true);
        EXPECT(LitTiles == Run.Pixels);
        Run.View.Lighting = nullptr;
        Options.bShadeBinning = false;
        Run.View.Sun = {-1, 0, 0, 1};
        Run.Draw(Static, {2});
        Run.Pixel(-.18f, {147, 0, 0, 255});
        Run.Pixel(.18f, {0, 0, 0, 255});
        Run.View.Sun = {0, 0, 1, 0};
        Run.Draw(Instances, {2}, .5f);
        Run.Pixel(-.24f, Yellow);
        Run.Pixel(.24f, Yellow);
        Run.Draw(Static, {}, 1, 3);
        Probe.Check(Device, ERoute::Empty);
        Run.Pixel(0, Clear);
        Run.Draw(Skin | Spline | Landscape, {0, 2, 2, 1});
        Probe.Check(Device, ERoute::Empty);
        Run.Pixel(-.66f, Red);
        Run.Pixel(-.30f, Blue);
        Run.Pixel(.66f, Cyan);

        // All deformation and clipping now belong to the material. The
        // dynamic surface fixture checks the same selected rows on both routes.
        const bool HasSoftware = Renderer.GetResolvedCaps().Raw.bShaderBufferInt64Atomics;
        Options.SoftwareExtent = 64;
        if (HasSoftware)
        {
            Run.Draw(Static, {2});
            Probe.Check(Device, ERoute::Software);
            EXPECT(Hardware == Run.Pixels);
            Run.Draw(Instances, {4}, 1, .3f);
            Probe.Check(Device, ERoute::Mixed);
            Run.Pixel(-.3f, Red);
            Run.Pixel(-.06f, Blue);
            Run.Pixel(.9f, Red);
            const auto MixedPixels = Run.Pixels;
            Options.bShadeBinning = true;
            Run.Draw(Instances, {4}, 1, .3f);
            Probe.Check(Device, ERoute::Mixed, false, true);
            EXPECT(MixedPixels == Run.Pixels);
            Options.bShadeBinning = false;
        }
        else Reject();

        Options.SoftwareExtent = 0;
        Run.View.Scene = BuildScene(EScene::Grid);
        Run.Draw(Instances, {2 * GridSize});
        Run.CheckGrid(0);
        Probe.Check(Device, ERoute::Hardware, true);
        Options.bShadeBinning = true;
        Run.Draw(Instances, {2 * GridSize});
        Run.CheckGrid(0);
        Probe.Check(Device, ERoute::Hardware, true, true);
        Options.bShadeBinning = false;
        if (HasSoftware)
        {
            Options.SoftwareExtent = 8;
            Run.Draw(Instances, {2 * GridSize});
            Run.CheckGrid(0);
            Probe.Check(Device, ERoute::Software, true);
        }
        Options.bShadeBinning = true;
        Run.Draw(Instances, {2 * GridSize});
        Run.CheckGrid(0);
        Probe.Check(Device, HasSoftware ? ERoute::Software : ERoute::Hardware, true, true);
        std::printf("GPUDriven visibility hardware=1 software=%u grid=%u checked bins, masks and tiles\n",
                    unsigned(HasSoftware), GridSize);
    }
    catch (...)
    {
        Run.View = Previous;
        if (!Renderer.DetachExternalFeature(&Probe)) Renderer.Shutdown();
        throw;
    }
    Run.View = Previous;
    if (!Renderer.DetachExternalFeature(&Probe))
    {
        Renderer.Shutdown();
        throw std::runtime_error("Cannot detach visibility probe");
    }

    auto* Counts = Run.Assets.Probe;
    EXPECT(Counts && Renderer.DetachExternalFeature(Counts));
    Run.Assets.Probe = nullptr;
    try
    {
        Run.View.Scene = BuildScene(EScene::Grid);
        Run.View.Heights = {};
        Run.View.Visibility = &Options;
        Options = {};
        MeasureVisibility(Run, "vis-tiles-hw");
        if (Renderer.GetResolvedCaps().Raw.bShaderBufferInt64Atomics)
        {
            Options.SoftwareExtent = 8;
            MeasureVisibility(Run, "vis-tiles-sw");
        }
        Options.SoftwareExtent = 0;
        Options.bShadeBinning = true;
        MeasureVisibility(Run, "vis-material-hw");
    }
    catch (...)
    {
        Run.View = Previous;
        throw;
    }
    Run.View = Previous;
    EXPECT(Renderer.AttachExternalFeature(Counts));
    Run.Assets.Probe = Counts;
}
