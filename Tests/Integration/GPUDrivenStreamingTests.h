// Copyright (c) 2026 Maho Engine contributors.
// Included after FRun. No blocking readback is performed by the render feature.
#pragma once

void TestStreaming(FRun& Run)
{
    using FRing = Streaming::FStreamingReadbackRing;
    using E = FRing::EResult;
    auto Spatial = GetSpatialAccelService();
    auto& Device = Run.Assets.Device;
    auto& Renderer = Run.Assets.Renderer;
    EXPECT(Spatial);
    auto Source = BuildScene(EScene::All);
    std::string Error;
    FVirtualTree Tree;
    FVirtualGeometry Geometry;
    EXPECT(BuildVirtualTree(*Source, Tree, Error));
    EXPECT(PrepareVirtualGeometry(*Source, Tree, {}, 1001, Geometry, Error));
    const auto Size = static_cast<std::size_t>(Geometry.FeedbackBytes);
    const auto Hzb = FOcclusion::Describe({Side, Side});
    struct FResources
    {
        IRHI& RHI;
        std::array<FRHIBufferHandle, 2> Buffers{};
        std::array<FRHITextureHandle, 2> Images{};
        ~FResources()
        {
            if (!RHI.IsInitialized() || RHI.GetDeviceFault() != ERHIDeviceFault::None) return;
            for (auto B : Buffers) if (B.IsValid()) RHI.DestroyBuffer(B);
            for (auto T : Images) if (T.IsValid()) RHI.DestroyTexture(T);
        }
    } Resources{Device};
    for (auto& B : Resources.Buffers)
    {
        B = Device.CreateBuffer({Size, ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "Test.Streaming"});
        EXPECT(B.IsValid());
    }
    for (auto& Image : Resources.Images)
    {
        Image = Device.CreateTexture(Hzb);
        EXPECT(Image.IsValid());
    }
    const auto Duplicate = std::array{Resources.Buffers.front(), Resources.Buffers.front()};
    FRing Broken(Device, Duplicate, Size), Ring(Device, Resources.Buffers, Size);
    EXPECT(!Broken.Acquire(Size) && !Ring.Acquire(Size+1));
    const auto Draft = Ring.Acquire(Size);
    EXPECT(Draft && !Ring.Commit(Draft, {}) && !Broken.Cancel(Draft) && Ring.Cancel(Draft) && !Ring.Cancel(Draft));
    const auto Saved = Run.View;
    auto History = FOcclusion{}.Prepare(Resources.Images[0], {Side, Side}, 0);
    FLighting Light{};
    Light.SkySH[0] = {1,1,1};
    FVisibility Raster{};
    Raster.bShadeBinning = true;
    auto& View = Run.View;
    View = {};
    View.VirtualGeometry = &Geometry;
    View.Heights = {&Run.Assets.HeightImage,1};
    View.Visibility = &Raster;
    View.Lighting = &Light;
    View.Occlusion = &History;

    std::vector<std::uint32_t> Requests, Feedback(Size/4);
    const auto Bytes = std::as_writable_bytes(std::span(Feedback));
    for (unsigned Cut = 0; Cut < 2; ++Cut)
    {
        auto TreeMask = BuildHierarchy(Geometry.Scene, *Spatial);
        EXPECT(TreeMask);
        View.Hierarchy = TreeMask;
        View.Scene = Geometry.Scene;
        if (!Cut)
        {
            View.VirtualGeometry = nullptr;
            const auto Number = Run.Tasks.Frame() + 1;
            EXPECT(Run.Tasks.Advance(Number).Frame == Number);
            EXPECT(!Renderer.RenderFrame(Run.Tasks, {.UserFrameData = &View}));
            View.VirtualGeometry = &Geometry;
        }
        std::array<FRing::FTicket,2> Tickets{};
        FRDGExecution Latest;
        for (auto& Ticket : Tickets)
        {
            Ticket = Ring.Acquire(Size);
            EXPECT(Ticket && Ring.Poll(Ticket, Bytes) == E::Invalid);
            Geometry.FeedbackDestination = Ticket.Destination;
            Latest = Run.Enqueue(Static, 1, 0);
            EXPECT(Ring.Commit(Ticket, Latest) && !Ring.Commit(Ticket, Latest) && !Ring.Cancel(Ticket));
            EXPECT(Renderer.WaitForSubmissions() && Latest.GetStatus() == ERDGSubmitStatus::Accepted);
            History = History.Prepare(Resources.Images[History.Current == Resources.Images[0] ? 1 : 0], {Side, Side}, 0);
        }
        EXPECT(!Ring.Acquire(Size) && Ring.Poll(Draft, Bytes) == E::Invalid);
        EXPECT(Ring.Poll(Tickets.front(), Bytes.first(Size - 1)) == E::Invalid);
        // Consume in reverse order. Submission acceptance alone cannot retire a slot.
        for (auto Ticket : {Tickets.back(), Tickets.front()})
        {
            const auto End = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            E State;
            do
            {
                State = Ring.Poll(Ticket, Bytes);
                if (State == E::Pending) std::this_thread::yield();
            } while (State == E::Pending && std::chrono::steady_clock::now() < End);
            EXPECT(State == E::Ready && Ring.Poll(Ticket, Bytes) == E::Invalid);
            EXPECT(PlanVirtualPages(Geometry, Feedback, 2, 1, Requests, Error));
            EXPECT(!Requests.empty());
        }
        Run.Read(Latest.Slot);
        // A coarse yellow section gives way to separate red and green sections.
        const auto Channel = [&](unsigned C)
        {
            const auto X = static_cast<unsigned>(.59f * Side);
            return std::to_integer<int>(Run.Pixels[(Side/2*Side + X)*4 + C]);
        };
        EXPECT(Channel(1) >= 71 && Channel(1) <= 73 && Channel(0) == (Cut ? 0 : Channel(1)));
        if (!Cut) EXPECT(PrepareVirtualGeometry(*Source, Tree, Requests, 1002, Geometry, Error));
    }
    // The stress case uses the same lights and camera for all graph slots.
    // Force one full cut, then exercise both HZB phases on the same 8192
    // instances. Wait only for CPU submission before swapping the history.
    Source = BuildScene(EScene::Grid);
    EXPECT(BuildVirtualTree(*Source, Tree, Error));
    Requests.resize(Tree.Parents.size());
    for (std::uint32_t I = 0; I < Requests.size(); ++I) Requests[I] = I;
    EXPECT(PrepareVirtualGeometry(*Source, Tree, Requests, 1003, Geometry, Error));
    auto Mask = BuildHierarchy(Geometry.Scene, *Spatial);
    EXPECT(Mask);
    View.Hierarchy = Mask;
    View.Scene = Geometry.Scene;
    View.Heights = {};
    Light.SkySH[0] = {4,4,4};
    History = FOcclusion{}.Prepare(History.Current, {Side, Side}, 1);
    const auto Step = [&]
    {
        auto Graph = Run.Enqueue(Instances, 1, 0);
        EXPECT(Renderer.WaitForSubmissions() && Graph.GetStatus() == ERDGSubmitStatus::Accepted);
        History = History.Prepare(Resources.Images[History.Current == Resources.Images[0] ? 1 : 0], {Side, Side}, 1);
        return Graph;
    };
    constexpr unsigned Warm = 72, Count = 64;
    for (unsigned I = 0; I < Warm; ++I) Step();
    FRHIResourceInspectStats Before{}, After{};
    Device.GetResourceInspectStats(Before);
    const auto Initial = Renderer.GetRDG()->GetTransientStats();
    const auto Counters = Device.GetCounters();
    std::array<FRDGExecution, Count> Submissions;
    std::array<double, Count> Times{};
    for (unsigned I = 0; I < Count; ++I)
    {
        const auto T0 = std::chrono::steady_clock::now();
        Submissions[I] = Step();
        Times[I] = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - T0).count();
    }
    const auto Final = Renderer.GetRDG()->GetTransientStats();
    Device.GetResourceInspectStats(After);
    Run.CheckSteady("combined", Before, After, Initial, Final, Counters, Submissions);
    Run.Read(Submissions.back().Slot);
    Run.CheckGrid(0);
    std::ranges::sort(Times);
    std::printf("GPUDriven combined instances=%u candidates=%zu warmup=%u graphs=%u "
        "advance_to_accept_p50_us=%.2f advance_to_accept_p95_us=%.2f\n",
        GridSize, View.Scene->Candidates.size(), Warm, Count, Times[Count/2], Times[Count*95/100]);
    Run.View = Saved;
    EXPECT(Device.GetCounters().ValidationErrors == 0);
    std::printf("GPUDriven streaming revision=1002 ring=2 bvh+hzb+nanomesh+visibility+lighting=ok\n");
}

void TestCaptures(FRun& Run)
{
    struct FPublish final : IRenderFeature
    {
        FVisibility Visibility{};
        std::array<FView, 2> Views{};
        bool SplitUses=false, Swap=false;
        std::int32_t GetOrder() const noexcept override { return -1; }
        std::string_view GetName() const noexcept override { return "Test.Capture"; }
        bool OnAttach(const FRenderContext&) override { return true; }
        void OnDetach(const FRenderContext&) noexcept override {}
        void OnRecord(const FRenderFrameContext& Ctx) override
        {
            for (auto& V : Views)
            {
                V = *Ctx.Blackboard->Find<FView>();
                V.VisibilityMask = Static;
                V.Visibility = &Visibility;
            }
            if (SplitUses)
            {
                // The sampled pixel sees the left instance in both captures.
                // The GI capture must reject it even though the ordinary
                // capture can see it. Changing order must not change intent.
                for (auto& V : Views)
                {
                    V.VisibilityMask=Instances;
                    V.ViewProjection[12]=.84f;
                }
                Views[Swap ? 0 : 1].IndirectCapture=true;
            }
            else Views[1].ViewProjection[12] = 3;
            Ctx.Blackboard->Emplace<FCaptures>(FCaptures{Views});
        }
    } Producer;
    auto& Renderer = Run.Assets.Renderer;
    const auto Old = Run.View;
    Run.View = {};
    Run.View.Scene = BuildScene(EScene::All);
    Run.View.Heights = {&Run.Assets.HeightImage, 1};
    EXPECT(Renderer.AttachExternalFeature(&Producer));
    try
    {
        Run.Draw(Dynamic, {2});
        Run.Pixel(-.18f, Blue);
        Run.Pixel(.18f, Green);
        Run.Assets.Probe->CheckCaptures(Run.Assets.Device);
        Producer.SplitUses=true;
        Run.View.Scene=BuildScene(EScene::All,false,{},true);
        const auto& S=*Run.View.Scene;
        EXPECT(S.Batches.size()==4);
        unsigned Main=0,Capture=0,GI=0;
        for (const auto& C : S.Candidates)
        {
            if (C.VisibilityMask!=Instances) continue;
            EXPECT(C.Batch==0);
            Main+=C.Intent.Allows(ERenderParticipation::MainView);
            Capture+=C.Intent.Allows(ERenderParticipation::Capture);
            GI+=C.Intent.Allows(ERenderParticipation::ContributeGI);
        }
        EXPECT(Main==3 && Capture==3 && GI==3); // two near sections + far LOD
        for (bool Swap : {false,true})
        {
            Producer.Swap=Swap;
            Run.Draw(Instances,{2});
            Run.Pixel(-.66f,Clear);
            Run.Pixel(.30f,Red);
            Run.Pixel(.66f,Blue);
            auto Result=Run.Assets.Probe->ReadCaptures(Run.Assets.Device);
            if (Swap) std::swap(Result[0],Result[1]);
            EXPECT((Result[0]==FCountProbe::FHalfPixel{0x3c00,0,0,0x3c00}
                && Result[1]==FCountProbe::FHalfPixel{}));
        }
        // The right-hand instance cannot add a layer excluded by its proxy.
        Run.Draw(Foliage,{});
        Run.Pixel(.30f,Clear);
    }
    catch (...)
    {
        if (!Renderer.DetachExternalFeature(&Producer)) Renderer.Shutdown();
        throw;
    }
    EXPECT(Renderer.DetachExternalFeature(&Producer));
    Run.View = Old;
}
