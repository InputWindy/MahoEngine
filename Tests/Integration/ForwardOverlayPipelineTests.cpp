// Copyright (c) 2026 Maho Engine contributors.
// Separate executable so neither Material nor HZB is required by a plain
// forward pipeline. This build opts into both capabilities.
#include "ForwardPipelineCases.h"

#include <ForwardRenderFeature/ForwardHZB.h>
#include <SpriteRenderFeature/SpriteRenderFeature.h>

#include <thread>

namespace
{
using FSpriteOverlay = Sprite::TSpriteRenderFeature<Sprite::FSceneOverlayTraits>;
static_assert(!FBasic::SupportsPipeline<FMobile::FVisibility, FMobile::FLightCulling,
                                        FMobile::FLighting, Forward::FExportDepth>());
struct FOverlayInput
{
    FInput Scene;
    std::span<const Sprite::FSprite> Sprites;
    bool OmitTarget = false, BadTarget = false;
};

template<bool Desktop>
struct TOverlayPolicy : TPolicy<Desktop>
{
    static constexpr bool bUseMaterial = true;
    static void OnBeforeRecordInline(FRenderFrameContext& Context)
    {
        if (!Context.UserFrameData) return Context.RequestAbort();
        const auto& In = *static_cast<const FOverlayInput*>(Context.UserFrameData);
        auto Base = Context;
        Base.UserFrameData = &In.Scene;
        FHostInputs::OnBeforeRecordInline(Base);
        Context.Blackboard->Emplace<FSpriteOverlay::FInput>(FSpriteOverlay::FInput{In.Sprites});
        if (In.OmitTarget) return;
        auto Desc = HZB::FHistory::Describe(Context.TargetExtent);
        Desc.Usage = Desc.Usage | ERHITextureUsage::TransferSrc;
        if (In.BadTarget) Desc.MipLevels = 1;
        Context.Blackboard->Emplace<Forward::FHZBTarget>().Current = Context.Builder.CreateTransientTexture(Desc);
    }
};

struct FCheckTraits
{
    using FConsumes = std::tuple<HZB::FPyramids>;
    static constexpr std::string_view Name = "Test.Pyramid";
    static constexpr std::int32_t Order = 700;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
};

// Inspect actual mip values. A later translucent quad and scene sprite
// change color without overwriting the opaque reverse depth.
class FCheckHZB final : public TRenderFeatureBase<FCheckTraits>
{
    using FResults = std::array<float,4>;
    FRHIBufferDesc Desc{sizeof(FResults), ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "Test.Mips"};
    FRHIBufferHandle Buffer{};
public:
    bool OnAttach(const FRenderContext& Context) override
    {
        Buffer = Context.RHI->CreateBuffer(Desc);
        return Buffer.IsValid();
    }
    void OnDeviceFault() noexcept override { Buffer = {}; }
    void OnDetach(const FRenderContext& Context) noexcept override
    {
        if (Buffer.IsValid()) Context.RHI->DestroyBuffer(std::exchange(Buffer, {}));
    }
    void OnRecord(const FRenderFrameContext& Context) override
    {
        const auto* Pyramids = Context.Blackboard->Find<HZB::FPyramids>();
        CHECK(Pyramids && Pyramids->Views.size() == 1);
        const auto Image = Pyramids->Views[0];
        const auto Texture = Context.Builder.GetTextureDesc(Image);
        CHECK(Texture && Texture->MipLevels >= 5 && Texture->Width > Size.Width/2);
        const auto Dst = Context.Builder.ImportExternalBuffer(Desc.DebugName, Buffer, Desc, ERHIBufferState::TransferDst);
        CHECK(Context.Builder.AddPass("Test.ProbeForwardHZB", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
        {
            if (!P.ReadTexture(Image, ERHITextureState::TransferSrc) || !P.WriteBuffer(Dst, ERHIBufferState::TransferDst))
                return {};
            return [=](const FRDGPassContext& C)
            {
                const auto Copy = [&](unsigned I, unsigned Level, int X)
                {
                    FRHITextureCopyRegion Region{};
                    Region.MipLevel = Level;
                    Region.TextureOffset = {X,0,0};
                    Region.Extent = {1,1,1};
                    C.CommandList.CopyTextureToBuffer(C.GetRHITexture(Image), C.GetRHIBuffer(Dst), Region, I*sizeof(float));
                };
                Copy(0,0,0);
                Copy(1,4,1);
                Copy(2,0,static_cast<int>(Size.Width/2));
                Copy(3,Texture->MipLevels-1,0);
            };
        }, ERDGPassFlags::NeverCull));
    }
    void Check(float Z)
    {
        auto Device = GetRHI();
        FResults Data{};
        CHECK(Device && Device->ReadbackBuffer(Buffer, std::as_writable_bytes(std::span(Data))));
        if (std::abs(Data[0]-Z) >= .0001f || std::abs(Data[1]-Z) >= .0001f)
            std::fprintf(stderr, "HZB expected %f values %f %f %f %f\n", Z, Data[0], Data[1], Data[2], Data[3]);
        CHECK(std::abs(Data[0]-Z) < .0001f && std::abs(Data[1]-Z) < .0001f);
        CHECK(Data[2] == 0 && Data[3] == 0); // padding and the last conservative mip
    }
};

template<bool Desktop>
void RunOverlay(const FWorkerPool& Pool, FTaskSystem& Tasks)
{
    using FPath = std::conditional_t<Desktop,FPlus,FMobile>;
    using FPost = std::conditional_t<Desktop,FDesktopPostProcessTraits,FMobilePostProcessTraits>;
    using FRenderer = TRenderFrameworkWithPolicy<TOverlayPolicy<Desktop>>;
    static_assert(!FRenderer::template SupportsPipeline<Forward::FExportDepth, Forward::FBuildHZB>());
    static_assert(!FRenderer::template SupportsPipeline<Forward::FBuildHZB, FCheckHZB>());

    typename FPath::FVisibility Visibility(Quad());
    typename FPath::FLightCulling Lights;
    typename FPath::FLighting Lighting;
    typename FPath::FTranslucency Alpha;
    FShadows::TProducer<FCascades> Shadows;
    typename FPost::FConfig Settings;
    if constexpr (Desktop) Settings.ToneMapping = EToneMapping::Reinhard;
    TPostProcessRenderFeature<FPost> Post(Settings);
    FSpriteOverlay Sprites;
    Forward::FExportDepth Depth;
    Forward::FBuildHZB Pyramid;
    FCheckHZB Check;
    TUIRenderFeature<FUIRenderTraits> UI;
    TOutputRenderFeature<FOutputTraits> Output;
    FRenderer Renderer;
    CHECK(Renderer.AssemblePipeline(Visibility, Lights, Shadows, Lighting, Depth, Pyramid,
                                    Alpha, Sprites, Check, Post, UI, Output));
    FRenderFrameworkDesc Desc;
    Desc.InitialExtent = Size;
    CHECK(Renderer.Initialize(Pool, std::move(Desc)));
    auto& Backend = Sprites.GetBackend();
    constexpr std::array<std::uint8_t,4> White{255,255,255,255};
    CHECK(Backend.AddAtlas({1,1}, std::as_bytes(std::span(White))) == 0u);
    const auto Tint = Backend.CreateInstance({1,0,0,.5f});
    auto* Materials = Renderer.GetMaterial();
    CHECK(Tint.IsValid() && Materials);
    const auto Limit = FClock::now() + std::chrono::seconds(20);
    while (!Materials->IsPermutationReady(Tint, Sprite::FactoryName, Sprite::PassName))
    {
        CHECK(FClock::now() < Limit);
        Materials->PumpAsyncCompilations();
        std::this_thread::yield();
    }

    const std::array QuadSprites{Sprite::FSprite{Tint,{0,0,160,180}}};
    FOverlayInput In;
    In.Scene.UI = Overlay();
    In.Sprites = QuadSprites;
    auto& Objects = In.Scene.Objects;
    Objects.resize(2);
    Objects[0].PositionScale[2] = .4f;
    Objects[1].PositionScale[2] = .8f;
    Objects[1].AlbedoOpacity = {0,0,0,.5f};
    Objects[1].Emission = {0,0,1};
    const auto Submit = [&] { return Renderer.RenderFrame(Tasks, {.UserFrameData = &In}); };
    Tasks.Advance(Tasks.Frame()+1);
    In.OmitTarget = true;
    CHECK(!Submit());
    In.OmitTarget = false;
    In.BadTarget = true;
    CHECK(!Submit());
    In.BadTarget = false;
    for (unsigned I = 0; I < 6; ++I)
    {
        const float Z = I % 2 ? .65f : .4f;
        Objects[0].PositionScale[2] = Z;
        auto Result = Submit();
        CHECK(Result && Renderer.WaitForSubmissions() && Result.GetStatus() == ERDGSubmitStatus::Accepted);
        CHECK(Backend.GetStats().Visible == 1 && Backend.GetStats().Draws == 1);
        std::uint32_t W{}, H{};
        FImage Image;
        CHECK(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color", Result.Slot, W, H, Image));
        CHECK(W == Size.Width && H == Size.Height);
        // The synchronous color read above joins this graphics submission.
        Check.Check(Z);
        // Before tone mapping, covered pixels are (.5, .125, .25),
        // uncovered ones (0, .25, .5). The UI is composited after it.
        Expect(Image, 80, 90, {85,28,51,255});
        Expect(Image, 240, 90, {0,51,85,255});
        Expect(Image, 1, 1, {255,0,0,255});
    }
    CHECK(!Renderer.GetRHI()->GetCounters().ValidationErrors);
    CHECK(!Renderer.GetRHI()->GetCounters().ValidationWarnings);
    Renderer.Shutdown();
    CHECK(Backend.WasCleanupSuccessful());
}

class FForwardOverlayPipelineTests final : public FEngineBase
{
    int OnRun() override try
    {
        RunOverlay<false>(WorkerPool(), TaskSystem());
        RunOverlay<true>(WorkerPool(), TaskSystem());
        return 0;
    }
    catch (const std::exception& E)
    {
        std::fprintf(stderr,"Forward overlay failed %s\n",E.what());
        return 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FForwardOverlayPipelineTests)
