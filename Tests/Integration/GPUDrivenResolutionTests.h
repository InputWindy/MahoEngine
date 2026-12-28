// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// Force 8,294,400 pixels into one material row. Its 129,600 workgroups
// exceed the portable X limit. Check both the generated command and output.
void TestLargeMaterial(FRun& Run)
{
    struct FProbe final : IRenderFeature
    {
        FRHIBufferDesc Desc{1024, ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "Test.BinArgs"};
        FRHIBufferHandle Buffer{};
        unsigned Words{}, Programs{}, Capacity{};
        std::int32_t GetOrder() const noexcept override { return 601; }
        std::string_view GetName() const noexcept override { return "Test.LargeMaterial"; }
        bool OnAttach(const FRenderContext& Ctx) override
        {
            Buffer = Ctx.RHI->CreateBuffer(Desc);
            return Buffer.IsValid();
        }
        void OnDetach(const FRenderContext& Ctx) noexcept override { Ctx.RHI->DestroyBuffer(Buffer); }
        void OnRecord(const FRenderFrameContext& Ctx) override
        {
            const auto* Main = Ctx.Blackboard->Find<FOutput>();
            if (!Main || !Main->Visibility.ShadeArguments.IsValid()) return Ctx.RequestAbort();
            const auto Input = Main->Visibility.ShadeArguments;
            const auto Bytes = Ctx.Builder.GetBufferSize(Input);
            if (Bytes > Desc.SizeBytes || Bytes % 4) return Ctx.RequestAbort();
            Words = static_cast<unsigned>(Bytes / 4);
            Programs = Main->Visibility.ResolveProgramCount;
            Capacity = Main->Visibility.ShadeCapacity;
            const auto Output = Ctx.Builder.ImportExternalBuffer("BinArgs", Buffer, Desc, ERHIBufferState::TransferDst);
            if (!Ctx.Builder.AddPass("Test.CopyArgs", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
            {
                if (!P.ReadBuffer(Input, ERHIBufferState::TransferSrc)
                    || !P.WriteBuffer(Output, ERHIBufferState::TransferDst)) return {};
                return [=](const FRDGPassContext& C)
                {
                    C.CommandList.CopyBuffer(C.GetRHIBuffer(Input), C.GetRHIBuffer(Output), Bytes);
                };
            }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
        }
    } Probe;
    auto& Renderer = Run.Assets.Renderer;
    auto& Device = Run.Assets.Device;
    auto Scene = std::make_shared<FScene>(*BuildScene(EScene::All));
    for (auto& Candidate : Scene->Candidates) Candidate.Draw.MaterialIndex = 1;
    FVisibility Path{};
    Path.bShadeBinning = true;
    FView View{};
    View.Visibility = &Path;
    View.VisibilityMask = Static;
    View.Heights = {&Run.Assets.HeightImage,1};
    View.Scene = Scene;
    View.ViewProjection[0] = View.ViewProjection[5] = 4;
    EXPECT(Renderer.AttachExternalFeature(&Probe));
    try
    {
        for (auto Extent : {FRHIExtent2D{3840,2160}, FRHIExtent2D{257,39}, FRHIExtent2D{Side,Side}})
        {
            const auto N = Run.Tasks.Frame()+1;
            EXPECT(Run.Tasks.Advance(N).Frame == N);
            const auto Graph = Renderer.RenderFrame(Run.Tasks, {.TargetExtent=Extent, .UserFrameData=&View});
            Run.Assets.Attached->Observe(Graph);
            EXPECT(Graph && Renderer.WaitForSubmissions() && Graph.GetStatus() == ERDGSubmitStatus::Accepted);
            std::uint32_t W{}, H{};
            EXPECT(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color", Graph.Slot,
                                                            W, H, Run.Pixels));
            EXPECT(W == Extent.Width && H == Extent.Height && Run.Pixels.size() == W*H*4ull);
            const auto& Caps = Device.GetCapabilities();
            std::vector<std::uint32_t> Args(Probe.Words);
            EXPECT(Device.ReadbackBuffer(Probe.Buffer, std::as_writable_bytes(std::span(Args))));
            EXPECT(Probe.Programs && Args.size() == 5ull*Probe.Programs + 4ull*Probe.Capacity);
            unsigned Occupied = 0, Pixels = 0;
            for (unsigned I = 0; I < 5*Probe.Programs; I+=5)
            {
                EXPECT(Args[I+1] == 1 && Args[I+2] == Pixels && !Args[I+3] && !Args[I+4]);
                if (Args[I]) ++Occupied;
                Pixels += Args[I];
            }
            EXPECT(Occupied == 1 && Pixels == W*H);
            Occupied = 0;
            for (unsigned I = 5*Probe.Programs; I + 3 < Args.size(); I+=4)
            {
                if (!Args[I]) continue;
                ++Occupied;
                EXPECT(Args[I] <= Caps.MaxComputeWorkGroupCount[0] && Args[I+1] <= Caps.MaxComputeWorkGroupCount[1]
                    && Args[I+2] == 1 && Args[I]*Args[I+1] >= (W*H + 63) / 64);
                std::printf("GPUDriven shade %ux%u single_material_groups=%ux%u\n", W, H, Args[I], Args[I+1]);
            }
            EXPECT(Occupied == 1);
            for (std::size_t I = 0; I < Run.Pixels.size(); I += 4)
                EXPECT(std::memcmp(Run.Pixels.data() + I, Green.data(), 4) == 0);
        }
    }
    catch (...)
    {
        if (!Renderer.DetachExternalFeature(&Probe)) Renderer.Shutdown();
        throw;
    }
    EXPECT(Renderer.DetachExternalFeature(&Probe));
}
