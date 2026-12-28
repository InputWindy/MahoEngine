// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// Only the test copies the indirect stream to the CPU. Verify the work
// distribution itself: equal colors alone could hide repeated full draws.
struct FResolveProbe final : IRenderFeature
{
    static constexpr unsigned Area = Side * Side;
    FRHIBufferDesc Desc{0, ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "Test.ResolveProbe"};
    FRHIBufferHandle Buffer{};
    TCompiledShader<FInspectDepthAtlas> Shader;
    unsigned Programs{}, Capacity{};
    bool Visibility{};
    std::int32_t GetOrder() const noexcept override { return 601; }
    std::string_view GetName() const noexcept override { return "Test.ResolvePrograms"; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        std::string Error;
        Shader = Ctx.ShaderCompiler->Compile<FInspectDepthAtlas>(Error);
        if (!Shader) return false;
        Desc.SizeBytes = (2*Area + 9ull*Ctx.Material->GetStats().InstanceCapacity) * 4;
        Buffer = Ctx.RHI->CreateBuffer(Desc);
        return Buffer.IsValid();
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        Ctx.RHI->DestroyBuffer(Buffer);
        Buffer = {};
    }
    void OnDeviceFault() noexcept override { Buffer = {}; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Main = Ctx.Blackboard->Find<FOutput>();
        const auto* Views = Ctx.Blackboard->Find<FRenderViews>();
        if (!Main || !Views) return Ctx.RequestAbort();
        const auto& V = Main->Visibility;
        Visibility = V.Ids.IsValid();
        Programs = V.ResolveProgramCount;
        Capacity = V.ShadeCapacity;
        const auto Args = V.ShadeArguments, Pixels = V.ShadePixels;
        auto& Graph = Ctx.Builder;
        const auto Size = (5ull*Programs+4ull*Capacity)*4;
        if (Programs)
        {
            if (!Visibility || !Args.IsValid() || !Pixels.IsValid() || !V.ShadeBins.IsValid()
                || Size + 8*Area > Desc.SizeBytes || Graph.GetBufferSize(Args) != Size
                || Graph.GetBufferSize(Pixels) != 4*Area) return Ctx.RequestAbort();
        }
        else if (Capacity || Args.IsValid() || Pixels.IsValid() || V.ShadeBins.IsValid())
            return Ctx.RequestAbort();
        const auto Depth = Graph.CreateTransientBuffer({Area*4,
            ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::GpuOnly, "Test.ResolveDepth"});
        if (!Graph.AddPass("Test.ResolveDepth", Ctx.Pipelines.GetOrCreateComputePipeline(Shader),
            FInspectDepthAtlas::FParameters{Views->Main.SceneDepth.Texture,Depth},Dispatch2D({Side,Side})))
            return Ctx.RequestAbort();
        const auto Dst = Graph.ImportExternalBuffer(Desc.DebugName, Buffer, Desc, ERHIBufferState::TransferDst);
        if (!Graph.AddPass("Test.CopyResolve", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
        {
            if (!P.ReadBuffer(Depth, ERHIBufferState::TransferSrc)
                || (Size && (!P.ReadBuffer(Args, ERHIBufferState::TransferSrc)
                    || !P.ReadBuffer(Pixels, ERHIBufferState::TransferSrc)))
                || !P.WriteBuffer(Dst, ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                const auto Out = C.GetRHIBuffer(Dst);
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Depth), Out, Area*4);
                if (!Size) return;
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Args), Out, Size, 0, Area*4);
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Pixels), Out, Area*4, 0, Area*4+Size);
            };
        }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }

    std::vector<std::uint32_t> Check(FRun& Run, unsigned Rows, unsigned Bodies, bool Hidden = false) const
    {
        // With no opaque rigid candidates Geometry takes the direct path.
        EXPECT(Visibility == (Run.View.Visibility && Bodies));
        const bool Split = Visibility && Bodies;
        EXPECT(Split == (Programs > 0));
        const auto Count = 5*Programs + 4*Capacity;
        std::vector<std::uint32_t> Data(Area + Count + (Split ? Area : 0u));
        EXPECT(Run.Assets.Device.ReadbackBuffer(Buffer, std::as_writable_bytes(std::span(Data))));
        if (Split)
        {
            // Some attached programs have no pixels. The two-dimensional
            // grid references only the 32 authored bodies, each 128 times.
            EXPECT(Programs > Bodies && Programs < Rows && Capacity >= Rows);
            const auto* Args = Data.data()+Area;
            unsigned Active = 0, Total = 0;
            for (unsigned I=0; I<Programs*5; I+=5)
            {
                EXPECT(Args[I+1]==1 && Args[I+2]==Total && !Args[I+3] && !Args[I+4]);
                if (!Args[I]) continue;
                EXPECT(Args[I]==Area/Bodies);
                ++Active;
                Total += Args[I];
            }
            EXPECT(Active == (Hidden ? 0 : Bodies) && Total == (Hidden ? 0 : Area));
            unsigned Slots = 0;
            for (unsigned I=Programs*5; I<Count; I+=4)
            {
                EXPECT(Args[I]<=1 && Args[I+1]==1 && Args[I+2]==1 && !Args[I+3]);
                Slots += Args[I];
            }
            EXPECT(Slots == (Hidden ? 0 : Rows));
            std::vector<bool> Seen(Area);
            for (unsigned I=0; I<Total; ++I)
            {
                const auto Address = Args[Count+I];
                EXPECT(Address < Area && !Seen[Address]);
                Seen[Address] = true;
            }
        }
        Data.resize(Area);
        return Data;
    }
};

void CheckResolvePrograms(FRun& Run, FVisibility& Raster, unsigned Rows, unsigned Bodies)
{
    FResolveProbe Probe;
    auto& Renderer = Run.Assets.Renderer;
    EXPECT(Renderer.AttachExternalFeature(&Probe));
    try
    {
        const auto Render = [&](bool Hidden = false)
        {
            const auto G = Run.Enqueue(Rows ? Instances : Static, 1, Hidden ? 3.f : 0.f);
            EXPECT(Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
            Run.Read(G.Slot);
            return Probe.Check(Run, Rows, Bodies, Hidden);
        };
        Run.View.Visibility = nullptr;
        const auto Depth = Render();
        const auto Color = Run.Pixels;
        EXPECT(std::ranges::any_of(Depth, [](auto Z){ return Z!=0; }));
        if (!Rows)
        {
            Run.Pixel(-.18f, Red);
            Run.Pixel(.18f, Clear);
        }
        Run.View.Visibility = &Raster;
        for (bool Bin : {false, true})
        {
            Raster.bShadeBinning = Bin;
            EXPECT(Render() == Depth && Run.Pixels == Color);
            const auto Empty = Render(true);
            EXPECT(std::ranges::all_of(Empty, [](auto Z){ return Z==0; }));
            EXPECT(std::ranges::all_of(Run.Pixels, [](auto X){ return X==std::byte{}; }));
        }
    }
    catch (...)
    {
        if (!Renderer.DetachExternalFeature(&Probe)) Renderer.Shutdown();
        throw;
    }
    EXPECT(Renderer.DetachExternalFeature(&Probe));
}

void TestMaskedOnlyResolve(FRun& Host)
{
    std::vector<FSurface> Surfaces;
    for (auto Id : Materials)
    {
        auto& S = Surfaces.emplace_back();
        S.Material = Id;
        S.Blend = ESurfaceBlend::Masked;
        S.Model = ESurfaceModel::Unlit;
        S.Color = {1,0,0,Id == Right ? 0.f : 1.f};
    }
    FGeometry Feature(Surfaces);
    auto& Renderer = Host.Assets.Renderer;
    FAssets Guard{Host.Assets.Device,Renderer};
    EXPECT(Renderer.AttachExternalFeature(&Feature));
    Guard.Attached = &Feature;
    WaitForPrograms(Feature,*Renderer.GetMaterial());
    FRun Run{Host.Assets,Host.Tasks,Host.ShadowInput};
    FRun::FScopedObserver Observer{Run,Feature};
    Run.View.Scene = BuildScene(EScene::All);
    Run.View.Heights = {&Host.Assets.HeightImage,1};
    FVisibility Raster{};
    CheckResolvePrograms(Run, Raster, 0, 0);
    EXPECT(Guard.Release());
}
