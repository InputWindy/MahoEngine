// Copyright (c) 2026 Maho Engine contributors.
// Standalone light grid. No geometry producer, depth, material service,
// indirect pass, shadow policy or lighting resolve is linked or required.
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <RenderFramework/RenderFramework.h>
#include <LightCullingRenderFeature/LightCullingRenderFeature.h>

#if __has_include(<GIRenderFeature/GIRenderFeature.h>) || __has_include(<LightingRenderFeature/LightingRenderFeature.h>)
#error Clustered culling must be usable independently of GI and deferred lighting
#endif

#include <algorithm>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::GPUDriven;
#define REQUIRE(Expr) do { if (!(Expr)) throw std::runtime_error( \
    std::string("ClusteredLight line ") + std::to_string(__LINE__) + " failed " #Expr); } while (false)

using FPolicy = TComposeRenderPolicy<RenderPolicyMixins::TMobileTBDRArch, RenderPolicyMixins::THeadlessSurface,
    RenderPolicyMixins::TPruneMaterial, RenderPolicyMixins::TEnableShaderCompiler>;
using FRenderer = TRenderFrameworkWithPolicy<FPolicy>;
using FGrid = TLightCullingTraits<true,false>;
using FCulling = TLightCullingRenderFeature<FGrid>;
using FMega = TLightCullingRenderFeature<TLightCullingTraits<false,true>>;
struct FUnrelatedMaterial; // no model definition or shader source
static_assert(std::is_same_v<FGrid, TLightCullingTraits<true,false,FUnrelatedMaterial>>);
static_assert(FRenderer::SupportsPipeline<FCulling>() && !FRenderer::SupportsPipeline<FMega>());
static_assert(!FGrid::Requirements.ReverseZ && !FGrid::Requirements.SampleCount
    && FGrid::Requirements.MinUniformBufferRange == 80 && !FGrid::Requirements.Material);

struct FInputTraits
{
    static constexpr std::string_view Name = "Test.Emitters";
    static constexpr int Order = 0;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
};
struct FInput final : TRenderFeatureBase<FInputTraits>
{
    FLocalLight Source{{-.5f,0,.5f},.2f};
    FLighting Light{};
    bool OtherMaterial = false;

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        Light.IncludeSceneLights = false;
        Light.Lights = {&Source, 1};
        Ctx.Blackboard->Emplace<FView>().Lighting = &Light;
        if (OtherMaterial)
        {
            // Intentionally no sampleable attachments. A different model
            // signature on the board must not affect grid declaration.
            auto& G = Ctx.Blackboard->Emplace<FRenderViews>().Main.GBuffer;
            G.ShadingSignature = {1, 2};
        }
    }
};

struct FProbeTraits
{
    using FConsumes = std::tuple<FGrid::FOutput>;
    static constexpr std::string_view Name = "Test.GridReadback";
    static constexpr int Order = 300;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
};

struct FProbe final : TRenderFeatureBase<FProbeTraits>
{
    static constexpr std::size_t Bytes = LightingShaders::GridWords * sizeof(std::uint32_t);
    FRHIBufferDesc Desc{Bytes, ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "Test.ClusteredGrid"};
    FRHIBufferHandle Buffer{};

    bool OnAttach(const FRenderContext& Ctx) override
    {
        Buffer = Ctx.RHI->CreateBuffer(Desc);
        return Buffer.IsValid();
    }
    void OnDeviceFault() noexcept override { Buffer = {}; }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Buffer.IsValid()) Ctx.RHI->DestroyBuffer(std::exchange(Buffer, {}));
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Output = Ctx.Blackboard->Find<FGrid::FOutput>();
        REQUIRE(Output && Output->GraphId == Ctx.Builder.GetGraphId() && Output->Views.size() == 1);
        const auto& Result = Output->Views[0];
        REQUIRE(Result.Count == 1 && Result.Table.IsValid() && !Result.Buffers.Reservoirs.IsValid());
        const auto Src = Result.Buffers.LightGrid;
        REQUIRE(Ctx.Builder.GetBufferSize(Src) == Bytes);
        const auto Dst = Ctx.Builder.ImportExternalBuffer(Desc.DebugName, Buffer, Desc, ERHIBufferState::TransferDst);
        REQUIRE(Ctx.Builder.AddPass("Test.InspectClusters", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Src, ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Dst, ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& Ctx)
            {
                Ctx.CommandList.CopyBuffer(Ctx.GetRHIBuffer(Src), Ctx.GetRHIBuffer(Dst), Bytes);
            };
        }, ERDGPassFlags::NeverCull));
    }
};

class FClusteredLightTests final : public FEngineBase
{
    int OnRun() override try
    {
        FInput Input;
        FCulling Culling;
        FProbe Probe;
        FRenderer Renderer;
        REQUIRE(Renderer.AssemblePipeline(Input, Culling, Probe));
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent = {64,64};
        REQUIRE(Renderer.Initialize(WorkerPool(), std::move(Desc)) && !Renderer.GetMaterial());
        auto Device = GetRHI();
        REQUIRE(Device);
        auto& Tasks = TaskSystem();
        Tasks.Advance(Tasks.Frame() + 1);
        const auto Draw = [&]
        {
            const auto Graph = Renderer.RenderFrame(Tasks);
            REQUIRE(Graph && Renderer.WaitForSubmissions() && Graph.GetStatus() == ERDGSubmitStatus::Accepted);
            std::vector<std::uint32_t> Words(LightingShaders::GridWords);
            REQUIRE(Device->WaitIdle() && Device->ReadbackBuffer(Probe.Buffer, std::as_writable_bytes(std::span(Words))));
            return Words;
        };
        const auto Grid = Draw();
        REQUIRE(std::ranges::count(Grid, 1u) > 0);
        FSurfaceCache Cards;
        Input.Light.SurfaceCache = &Cards;
        REQUIRE(Draw() == Grid);
        Input.Light.SurfaceCache = nullptr;
        Input.Light.bRequireShadows = true;
        Input.Source.ShadowProjection = 1;
        REQUIRE(Draw() == Grid);
        Input.Light.bRequireShadows = false;
        Input.Source.ShadowProjection = 0;
        Input.OtherMaterial = true;
        REQUIRE(Draw() == Grid);
        Input.OtherMaterial = false;
        Input.Source.Position[0] = .5f;
        REQUIRE(Draw() != Grid);
        Input.Source.Position[0] = -.5f;
        Input.Light.Path = ELightPath::MegaLights;
        REQUIRE(!Renderer.RenderFrame(Tasks));
        Input.Light.Path = ELightPath::Clustered;
        REQUIRE(Draw() == Grid);
        REQUIRE(!Device->GetCounters().ValidationWarnings && !Device->GetCounters().ValidationErrors);
        Renderer.Shutdown();
        std::printf("ClusteredLight words=%zu gi_equal=1 shadow_equal=1 material_equal=1 moved_differs=1 recovered=1\n", Grid.size());
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr, "%s\n", Error.what());
        return 1;
    }
};
} // namespace
MAHO_IMPLEMENT_ENGINE(FClusteredLightTests)
