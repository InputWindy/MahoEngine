// Copyright (c) 2026 Maho Engine contributors.
// Both real forward paths, cascaded shadows, post, UI and offscreen output.
// No material service, bindless descriptors, gameplay world or deferred path.
#include "ForwardPipelineCases.h"

namespace
{
// Capture the culled indirect stream and cluster masks in diagnostic graphs
// only. Pixel tests alone cannot detect a missing culler or empty work saved.
struct FProbeTraits
{
    static constexpr std::string_view Name = "Test.ForwardProbe";
    static constexpr std::int32_t Order = 450;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
};

template<bool Desktop>
class TProbe final : public TRenderFeatureBase<FProbeTraits>
{
    using FGrid = Forward::FLightGrid;
    using FCommand = FRHIDrawIndexedIndirectCommand;
    struct FReadback
    {
        std::array<FCommand,4> Commands;
        std::array<std::uint32_t,FGrid::Cells*FGrid::Masks> Masks;
    };
    FRHIBufferDesc Desc{sizeof(FReadback), ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "Test.Forward"};
    FRHIBufferHandle Buffer{};
public:
    bool Inspect = false;
    bool OnAttach(const FRenderContext& Ctx) override
    {
        if constexpr (Desktop)
        {
            Buffer = Ctx.RHI->CreateBuffer(Desc);
            return Buffer.IsValid();
        }
        else return true;
    }
    void OnDeviceFault() noexcept override { Buffer = {}; }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Buffer.IsValid()) Ctx.RHI->DestroyBuffer(std::exchange(Buffer, {}));
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (!Inspect) return;
        if constexpr (Desktop)
        {
            const auto* Draws = FPlus::FLightingTraits::FVisibility::Read(Ctx);
            const auto* Lights = Forward::TGraphOutput<FGrid>::Read(Ctx);
            CHECK(Draws && Draws->OpaqueCount == 2 && Draws->AlphaCount == 2 && Lights);
            CHECK(Ctx.Builder.GetBufferSize(Draws->Objects) == 6*112);
            const auto Src = Draws->Inputs.Commands, Cells = Lights->Inputs.ForwardCells;
            const auto Dst = Ctx.Builder.ImportExternalBuffer("Test.Forward", Buffer, Desc, ERHIBufferState::TransferDst);
            CHECK(Ctx.Builder.AddPass("Test.InspectForward", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
            {
                if (!P.ReadBuffer(Src, ERHIBufferState::TransferSrc) || !P.ReadBuffer(Cells, ERHIBufferState::TransferSrc)
                    || !P.WriteBuffer(Dst, ERHIBufferState::TransferDst)) return {};
                return [=](const FRDGPassContext& C)
                {
                    C.CommandList.CopyBuffer(C.GetRHIBuffer(Src), C.GetRHIBuffer(Dst), sizeof(FReadback::Commands));
                    C.CommandList.CopyBuffer(C.GetRHIBuffer(Cells), C.GetRHIBuffer(Dst), sizeof(FReadback::Masks),
                                             0, offsetof(FReadback, Masks));
                };
            }, ERDGPassFlags::NeverCull));
        }
        else
        {
            const auto* Draws = FMobile::FLightingTraits::FVisibility::Read(Ctx);
            const auto* Lights = Forward::TGraphOutput<Forward::FSimpleList>::Read(Ctx);
            CHECK(Draws && Draws->Opaque.size() == 3 && Draws->Alpha.size() == 1);
            CHECK(Lights && Lights->Count == 1);
            CHECK(Ctx.Builder.GetBufferSize(Draws->Objects) == 4*112);
        }
    }
    void Check() const requires Desktop
    {
        auto Device = GetRHI();
        FReadback Result{};
        CHECK(Device && Device->ReadbackBuffer(Buffer, std::as_writable_bytes(std::span(&Result,1))));
        const auto& Commands = Result.Commands;
        CHECK(Commands[0].InstanceCount == 2 && Commands[0].IndexCount == 6);
        CHECK(Commands[1].InstanceCount == 1 && Commands[1].IndexCount == 3);
        CHECK(Commands[2].InstanceCount == 0 && Commands[3].InstanceCount == 1);
        // The first light occupies only part of the grid. The second one
        // lies entirely outside the frustum. No stale cell may retain it.
        unsigned Hits = 0;
        for (unsigned I = 0; I < Result.Masks.size(); ++I)
        {
            CHECK(!Result.Masks[I] || (I % FGrid::Masks == 0 && Result.Masks[I] == 1));
            Hits += Result.Masks[I] != 0;
        }
        CHECK(Hits > 0 && Hits < FGrid::Cells/2);
    }
};

template<bool Desktop, bool Atlas = false, bool Dynamic = false>
void Measure(auto& Renderer, FTaskSystem& Tasks, FInput& In, bool Filter = false)
{
    In.Objects.clear();
    for (unsigned I = 0; I < 2048; ++I)
    {
        Forward::FObject O;
        O.PositionScale = {float(I%32)/16.f - .96875f + (I < 1024 ? 0 : 4),
                           float((I/32)%32)/16.f - .96875f, .4f, .025f};
        O.Section = I % 3;
        // Hold the visible image fixed. Exclude the off-frustum half before
        // GPU culling, half by purpose and half by visibility layer.
        if (Filter && I >= 1024)
        {
            if (I & 1u) O.Intent.Set(Gameplay::ERenderParticipation::MainView,false);
            else O.VisibilityMask = 0;
        }
        if constexpr (Atlas)
        {
            O.AtlasRegion = I % 2;
            O.Program = I % (Dynamic ? 8u : 4u);
            if constexpr (Dynamic)
                if (O.Program == 6) O.AlphaCutoff = .5f;
            O.Custom0 = {.5f,.2f,.7f,1};
        }
        O.AlbedoOpacity[3] = I % 16 == 0 ? .5f : 1.f;
        In.Objects.push_back(O);
    }
    In.Lights.clear();
    for (unsigned I = 0; I < 32; ++I)
        In.Lights.push_back({{float(I%8)/4.f-.875f, float(I/8)/2.f-.75f, .55f, .36f}, {.25f,.25f,.25f}});
    [[maybe_unused]] unsigned Tick = 0;
    const auto Submit = [&]
    {
        if constexpr (Dynamic) In.Time = float(Tick++%64)/64.f;
        return Renderer.RenderFrame(Tasks, {.UserFrameData = &In});
    };
    Tasks.Advance(Tasks.Frame()+1);
    for (unsigned I = 0; I < 144; ++I) CHECK(Submit());
    CHECK(Renderer.WaitForSubmissions());
    Tasks.Advance(Tasks.Frame()+1);
    const auto Before = Renderer.GetRHI()->GetCounters();
    std::array<FRDGExecution, 96> Runs;
    std::vector<double> Cpu, Gpu;
    Cpu.reserve(Runs.size());
    Gpu.reserve(Runs.size());
    std::uint64_t Last = 0, Creates = 0, Destroys = 0;
    for (auto& Run : Runs)
    {
        const auto Start = FClock::now();
        Run = Submit();
        Cpu.push_back(std::chrono::duration<double,std::micro>(FClock::now()-Start).count());
        CHECK(Run);
        const auto& Stats = Renderer.GetLastCompileStats();
        const auto& Pool = Stats.Transient;
        Creates += Pool.TextureCreates + Pool.BufferCreates + Pool.HeapCreates;
        Destroys += Pool.TextureDestroys + Pool.BufferDestroys + Pool.HeapDestroys;
        const auto& Times = Renderer.GetLastGpuTimings();
        if (Times.empty() || Times.front().GraphId < Runs.front().GraphId
            || Times.front().GraphId <= Last || Times.size() != Stats.ExecutedPassCount) continue;
        Last = Times.front().GraphId;
        double Sum = 0;
        unsigned Count = 0;
        for (const auto& Pass : Times)
        {
            CHECK(Pass.GraphId == Last && std::isfinite(Pass.DurationMs) && Pass.DurationMs >= 0);
            if (Pass.PassName.starts_with("Forward."))
            {
                Sum += Pass.DurationMs * 1000;
                ++Count;
            }
        }
        CHECK(Count == (Desktop ? 4 : 2));
        Gpu.push_back(Sum);
    }
    CHECK(Renderer.WaitForSubmissions());
    const auto After = Renderer.GetRHI()->GetCounters();
    for (const auto& Run : Runs) CHECK(Run.GetStatus() == ERDGSubmitStatus::Accepted);
    if (Renderer.GetLastCompileStats().TimedPassCount == Renderer.GetLastCompileStats().ExecutedPassCount)
        CHECK(!Gpu.empty());
    CHECK(Before.BlockingUploads == After.BlockingUploads && Before.Readbacks == After.Readbacks);
    const auto Percentile = [](auto& Samples, unsigned P)
    {
        if (Samples.empty()) return -1.;
        std::ranges::sort(Samples);
        return Samples[(Samples.size()-1)*P/100];
    };
    std::printf("Forward path=%s atlas=%d dynamic=%d %ux%u instances=2048 eligible=%u lights=32 graphs=%zu render_us_p50=%.2f render_us_p95=%.2f"
                " gpu_samples=%zu gpu_forward_sum_us_p50=%.2f gpu_forward_sum_us_p95=%.2f creates=%llu destroys=%llu\n",
                Desktop ? "ForwardPlus" : "Mobile", int(Atlas), int(Dynamic), Size.Width, Size.Height,
                Filter ? 1024u : 2048u, Cpu.size(),
                Percentile(Cpu,50), Percentile(Cpu,95), Gpu.size(), Percentile(Gpu,50), Percentile(Gpu,95),
                static_cast<unsigned long long>(Creates), static_cast<unsigned long long>(Destroys));
    CHECK(!Creates && !Destroys);
}

template<bool Desktop, bool Async = false>
void Run(const FWorkerPool& Pool, FTaskSystem& Tasks)
{
    using FPath = std::conditional_t<Desktop,FPlus,FMobile>;
    using FPost = std::conditional_t<Desktop,FDesktopPostProcessTraits,FMobilePostProcessTraits>;
    using FRenderer = TRenderFrameworkWithPolicy<TPolicy<Desktop,Async>>;
    typename FPath::FVisibility Visibility(Quad());
    typename FPath::FLightCulling Lights;
    typename FPath::FLighting Lighting;
    typename FPath::FTranslucency Alpha;
    FShadows::TProducer<FCascades> Shadows;
    typename FPost::FConfig Settings;
    if constexpr (Desktop) Settings.ToneMapping = EToneMapping::Reinhard;
    TPostProcessRenderFeature<FPost> Post(Settings);
    TUIRenderFeature<FUIRenderTraits> UI;
    TOutputRenderFeature<FOutputTraits> Output;
    TProbe<Desktop> Probe;
    FRenderer Renderer;
    CHECK(Renderer.AssemblePipeline(Output, UI, Post, Probe, Alpha, Lighting, Shadows, Lights, Visibility));
    FRenderFrameworkDesc Desc;
    Desc.InitialExtent = Size;
    Desc.DebugName = Desktop ? "ForwardPlus" : "MobileForward";
    if (!Renderer.Initialize(Pool, std::move(Desc)))
        throw std::runtime_error(std::string(Renderer.GetLastError()) + " / " + std::string(Visibility.GetAttachError())
            + " / " + std::string(Lights.GetAttachError()) + " / " + std::string(Lighting.GetAttachError())
            + " / " + std::string(Post.GetAttachError()));
    CHECK(Renderer.GetActiveFeatureCount() == 9);
    auto Caps = Renderer.GetResolvedCaps();
    CHECK(Caps.bMultiDrawIndirectActive == Desktop && !Caps.bBindlessActive && !Renderer.GetMaterial());
    CHECK(CheckRenderRequirements(FPath::FTranslucency::FFeatureTraits::Requirements, Caps));
    auto Small = Caps;
    Small.Raw.MaxStorageBufferRange = 111;
    CHECK(!CheckRenderRequirements(FPath::FVisibility::FFeatureTraits::Requirements, Small));
    Caps.Raw.bReadOnlyDepthAttachment = false;
    CHECK(!CheckRenderRequirements(FPath::FTranslucency::FFeatureTraits::Requirements, Caps));
    CHECK(CheckRenderRequirements(FPath::FLightingTraits::Requirements, Caps));
    Caps.bMultiDrawIndirectActive = false;
    CHECK(!CheckRenderRequirements(FPlus::FVisibility::FFeatureTraits::Requirements, Caps));
    CHECK(CheckRenderRequirements(FMobile::FVisibility::FFeatureTraits::Requirements, Caps));
    Caps.Raw.MaxComputeWorkGroupInvocations = 0;
    CHECK(!CheckRenderRequirements(FPlus::FLightCulling::FFeatureTraits::Requirements, Caps));
    CHECK(CheckRenderRequirements(FMobile::FLightCulling::FFeatureTraits::Requirements, Caps));

    FInput In;
    In.UI = Overlay();
    Forward::FObject Base;
    Base.PositionScale[2] = .4f;
    In.Objects = {Base};
    const auto Submit = [&]
    {
        const auto Result = Renderer.RenderFrame(Tasks, {.UserFrameData = &In});
        if (!Result) throw std::runtime_error(std::string(Renderer.GetLastError()));
        return Result;
    };
    const auto Read = [&]
    {
        const auto Result = Submit();
        CHECK(Renderer.WaitForSubmissions() && Result.GetStatus() == ERDGSubmitStatus::Accepted);
        CHECK(!Renderer.GetBlackboard().template Contains<Forward::FView>());
        CHECK(!Renderer.GetBlackboard().template Contains<typename FPath::FLightingTraits::FOutput>());
        const auto* Views = Renderer.GetBlackboard().template Find<FRenderViews>();
        CHECK(Views && Views->Main.SceneDepth.ReverseZ && Views->Main.SceneDepth.Texture.IsValid()
              && Views->Main.SceneColor.Texture.IsValid() && Views->Main.DisplayColor.Texture.IsValid()
              && Views->Main.OutputColor.Texture.IsValid());
        CHECK(UI.GetLastFrameStats().DrawCalls == 1);
        FImage Image;
        std::uint32_t W{}, H{};
        CHECK(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color", Result.Slot, W, H, Image));
        CHECK(W == Size.Width && H == Size.Height && Image.size() == 4*W*H);
        Expect(Image, 1, 1, {255,0,0,255});
        return Image;
    };

    Tasks.Advance(Tasks.Frame()+1);
    std::array Limits{FRenderAllocation{.Feature=&Visibility,.WorkItems=0,.Bytes=111}};
    CHECK(!Renderer.RenderFrame(Tasks, {.UserFrameData=&In,.Budget={.Allocations=Limits}}));
    CHECK(Limits[0].Usage.Rejected);
    Limits[0].Bytes = UINT64_MAX;
    CHECK(Renderer.RenderFrame(Tasks, {.UserFrameData=&In,.Budget={.Allocations=Limits}}));
    CHECK(Limits[0].Usage.Charged==1 && Limits[0].Usage.OverTarget && Limits[0].Usage.Bytes>=112);
    CHECK(Renderer.WaitForSubmissions());
    In.Objects[0].Program = 1;
    In.Objects[0].Custom0 = {0,0,0,0};
    In.Objects[0].Custom1 = {1,0,0,0};
    Expect(Read(), 80, 90, {128,0,0,255});
    In.Objects[0].Program = 2;
    Expect(Read(), 80, 90, {0,85,0,255});
    In.Objects[0].Program = 3;
    CHECK(!Renderer.RenderFrame(Tasks, {.UserFrameData = &In}));
    In.Objects[0] = Base;
    const auto Baked = Read();
    Expect(Baked, 80, 90, {0,85,0,255});
    In.Sun = {2,0,0};
    const auto Lit = Read();
    Expect(Lit, 80, 90, {0,85,0,255});
    CHECK(Pixel(Lit, 240, 90)[0] > 65);
    using E = Gameplay::ERenderParticipation;
    In.Objects[0].Intent.Set(E::ReceiveShadow,false);
    const auto Unshadowed = Read();
    CHECK(Pixel(Unshadowed,80,90)[0] > 65);
    CHECK(Pixel(Unshadowed,240,90) == Pixel(Lit,240,90));
    In.Objects[0].Intent.Set(E::ReceiveShadow,true);
    In.Strength = 0;
    CHECK(Read() == Unshadowed);
    In.Strength = 1;
    In.Sun = {};
    In.Lights.push_back({{.5f,0,.65f,.4f}, {0,0,3}});
    const auto Point = Read();
    Expect(Point, 80, 90, {0,85,0,255});
    CHECK(Pixel(Point, 240, 90)[2] > 35);

    Forward::FObject Near, Far, Behind;
    Near.PositionScale[2] = .8f;
    Near.Emission = {0,0,1};
    Near.AlbedoOpacity = {0,0,0,.5f};
    Far = Behind = Near;
    Far.PositionScale[2] = .6f;
    Far.Emission = {1,0,0};
    Behind.PositionScale[2] = .2f;
    Behind.Emission = {10,10,10};
    In.Objects = {Near, Behind, Base, Far};
    In.Lights.clear();
    const auto Mixed = Read();
    Expect(Mixed, 80, 90, {51,28,85,255});
    std::ranges::reverse(In.Objects);
    CHECK(Read() == Mixed);

    // A blocked source row between two retained rows must not shift the
    // material, alpha order or firstInstance of a compacted draw. UI stays
    // on (Read checks it) even if this view excludes all scene objects.
    In.Objects = {Far,Base,Near};
    In.Objects[0].Intent.Set(E::MainView,false);
    In.Objects[1].VisibilityMask = 2;
    In.Objects[2].Intent.Set(E::Capture,false);
    Expect(Read(),80,90,{0,51,85,255});
    In.bCapture = true;
    Expect(Read(),80,90,{85,51,0,255});
    In.VisibilityMask = 1;
    Expect(Read(),80,90,{85,0,0,255});
    In.VisibilityMask = 0;
    Expect(Read(),80,90,{0,0,0,255});
    In.Objects[2].Intent.Flags = 0x80000000u;
    CHECK(!Renderer.RenderFrame(Tasks, {.UserFrameData = &In}));
    In.bCapture = false;
    In.VisibilityMask = ~0u;
    In.Objects = {Near,Behind,Base,Far};
    CHECK(Read() == Mixed);

    In.Direction[0] = std::numeric_limits<float>::infinity();
    CHECK(!Renderer.RenderFrame(Tasks, {.UserFrameData = &In}));
    In.Direction[0] = 0;
    In.Objects = {Near, Base, Far};
    In.Objects[0].Section = 4;
    In.Objects[2].Section = 3;
    In.Objects[0].PositionScale[2] = In.Objects[2].PositionScale[2] = 0;
    CHECK(Read() == Mixed);
    std::ranges::reverse(In.Objects);
    CHECK(Read() == Mixed);

    auto Culled = Base;
    Culled.PositionScale[0] = -5;
    auto Quarter = Base;
    Quarter.Section = 1;
    auto Missing = Behind;
    Missing.PositionScale[0] = 10;
    auto CaptureOnly = Base;
    CaptureOnly.Section = 2; // would create a third opaque indirect command
    CaptureOnly.Intent.Set(E::MainView,false);
    auto HiddenAlpha = Near;
    HiddenAlpha.VisibilityMask = 0;
    In.Objects = {CaptureOnly, Base, Quarter, HiddenAlpha, Near, Culled, Missing, Base};
    In.Lights = {{{.25f,.25f,.5f,.1f}, {1,0,0}}, {{6,6,6,.5f}, {1,0,0}}};
    Probe.Inspect = true;
    static_cast<void>(Read());
    if constexpr (Desktop) Probe.Check();
    Probe.Inspect = false;
    In.Lights.clear();
    In.Objects.clear();
    Expect(Read(), 80, 90, {0,0,0,255});
    In.Objects = {Base};
    const auto Rejected = [&] { CHECK(!Renderer.RenderFrame(Tasks, {.UserFrameData = &In})); };
    In.MissingShadow = true;
    Rejected();
    In.MissingShadow = false;
    In.Objects[0].Section = 5;
    Rejected();
    In.Objects[0] = Base;
    In.Objects[0].Rotation[0] = std::numeric_limits<float>::quiet_NaN();
    Rejected();
    In.Objects[0] = Base;
    const auto Limit = Desktop ? Forward::FLightGrid::Capacity : Forward::FSimpleList::Capacity;
    In.Lights.resize(Limit+1, {{0,0,.6f,1}, {0,0,0}});
    Rejected();
    In.Lights.resize(Limit);
    In.Lights.back() = {{.5f,0,.65f,.4f}, {0,0,3}};
    CHECK(Read() == Point);
    In.Lights.clear();
    CHECK(Read() == Baked);
    if constexpr (!Async)
    {
        Measure<Desktop>(Renderer, Tasks, In);
        Measure<Desktop>(Renderer, Tasks, In, true);
    }
    CHECK(!Renderer.GetRHI()->GetCounters().ValidationErrors);
    CHECK(!Renderer.GetRHI()->GetCounters().ValidationWarnings);
    Renderer.Shutdown();
}

// A project can replace GI without touching either geometry backend.
// Invalid source and exceptions must be recoverable after engine startup.
struct FProjectGI : Forward::FBakedGI
{
    inline static unsigned Calls = 0;
    static const char* Source()
    {
        if (++Calls == 1) throw std::runtime_error("Test.GI");
        if (Calls == 2) return nullptr;
        return Forward::FBakedGI::Source();
    }
};

void ProjectShaderFailure()
{
    using FPath = Forward::TForwardPipeline<Forward::TMobileTraits<
        Forward::FCPUVisibility, Forward::FSimpleLights, FProjectGI>>;
    auto Compiler = GetShaderCompiler();
    CHECK(Compiler && !FProjectGI::Calls);
    FRenderContext Context{.ShaderCompiler = &*Compiler};
    FPath::FLighting Lighting;
    bool Threw = false;
    try { (void)Lighting.OnAttach(Context); }
    catch (const std::runtime_error& E) { Threw = std::string_view{E.what()} == "Test.GI"; }
    CHECK(Threw && !Lighting.OnAttach(Context));
    CHECK(!Lighting.GetAttachError().empty());
    CHECK(Lighting.OnAttach(Context) && Lighting.GetAttachError().empty());
    Lighting.OnDetach(Context);
}

#include "ForwardAtlasCases.h"

class FForwardPipelineTests final : public FEngineBase
{
    int OnRun() override try
    {
        ProjectShaderFailure();
        Run<false>(WorkerPool(), TaskSystem());
        Run<true>(WorkerPool(), TaskSystem());
        Run<true,true>(WorkerPool(), TaskSystem());
        RunAtlas<false>(WorkerPool(), TaskSystem());
        RunAtlas<true>(WorkerPool(), TaskSystem());
        RunSingleTexture(WorkerPool(), TaskSystem());
        return 0;
    }
    catch (const std::exception& E)
    {
        std::fprintf(stderr, "ForwardPipeline failed %s\n", E.what());
        return 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FForwardPipelineTests)
