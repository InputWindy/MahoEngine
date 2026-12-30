// Copyright (c) 2026 Maho Engine contributors.
// Five independent link closures. No material instance, geometry producer,
// shadow page generator, gameplay framework or window is present.
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <RenderFramework/RenderFramework.h>
#include <GPUDriven/View.h>
#include <LightingRenderFeature/LightingRenderFeature.h>
#include <ShadowRenderFeature/ShadowRenderFeature.h>

#ifndef MAHO_TEST_SHADOW_MODE
#error Select one lighting policy
#endif
#if MAHO_TEST_SHADOW_MODE == 1 || MAHO_TEST_SHADOW_MODE == 4
#include <ShadowRenderFeature/CSMSampling.h>
#endif
#if MAHO_TEST_SHADOW_MODE == 2 || MAHO_TEST_SHADOW_MODE == 4
#include <ShadowRenderFeature/VSMSampling.h>
#endif
#if MAHO_TEST_SHADOW_MODE != 2 && MAHO_TEST_SHADOW_MODE != 4 && __has_include(<VirtualShadowMap/Sampling.h>)
#error Only targets selecting VSM should see virtual shadow types
#endif

#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
namespace GD = Maho::GPUDriven;
namespace Sh = Maho::Shadow;
using U = ERHITextureUsage;
using EPixelFormat = ERHIFormat;
constexpr FRHIExtent2D Extent{16, 16};
constexpr char ReadbackTarget[] = "LightingPolicy.Result";
#define REQUIRE(Expr) do { if (!(Expr)) throw std::runtime_error( \
    std::string("LightingPolicy line ") + std::to_string(__LINE__) + " failed " #Expr); } while (false)

// A project-defined output. The receiver must use this shader block, including
// its size requirement, without any entry in an engine-owned variant list.
struct FProjectSampling
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(ProjectVisibility, 32)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr FRenderRequirements Requirements{.MinUniformBufferRange = 32 * sizeof(FShaderFloat4)};
    enum class EFailure { None, Null, Exception };
    static inline EFailure Failure = EFailure::None;
    static const char* Source()
    {
        if (Failure == EFailure::Null) return nullptr;
        if (Failure == EFailure::Exception) throw std::runtime_error("Test sampling source");
        return R"glsl(
float SampleDirectionalShadow(vec3 world, vec3 normal, vec2 pixel) {
    return uintBitsToFloat(ProjectVisibility[31].x);
}
float SampleLocalShadow(uint projection, vec3 world, vec2 pixel) { return 1.; }
)glsl";
    }
    const FParameters& GetParameters() const noexcept { return Inputs; }
    bool IsEnabled() const noexcept { return Inputs.ProjectVisibility.IsValid(); }
    bool IsValidFor(const FRDGGraphView& Graph) const noexcept { return IsEnabled() && Graph.GetGraphId() == GraphId; }
    bool MatchesLocalLight(std::uint32_t, Sh::ELocal, const FShaderFloat3&, float) const noexcept { return false; }

    bool Bind(const FRenderFrameContext& Ctx)
    {
        std::array<FShaderFloat4, 32> Rows{};
        Rows.back()[0] = .25f;
        GraphId = Ctx.Builder.GetGraphId();
        Inputs.ProjectVisibility = Ctx.Builder.CreateTransientBuffer(
            {sizeof(Rows), ERHIBufferUsage::Uniform, ERHIMemoryUsage::CpuToGpu, "LightingPolicy.Visibility"},
            std::as_bytes(std::span(Rows)));
        return IsEnabled();
    }

    FParameters Inputs{};
    std::uint64_t GraphId{};
};

static_assert(Sh::CSamplingPolicy<FProjectSampling>);
static_assert(GetShaderFields<FProjectSampling::FParameters>().size() == 1);

#if MAHO_TEST_SHADOW_MODE == 0
using FP = Sh::TShadowPipeline<>;
#elif MAHO_TEST_SHADOW_MODE == 1
using FP = Sh::TShadowPipeline<Sh::FCSMSampling>;
#elif MAHO_TEST_SHADOW_MODE == 2
using FP = Sh::TShadowPipeline<Sh::FVSMSampling>;
#elif MAHO_TEST_SHADOW_MODE == 3
using FP = Sh::TShadowPipeline<FProjectSampling>;
#elif MAHO_TEST_SHADOW_MODE == 4
using FP = Sh::TShadowPipeline<Sh::FCSMSampling, Sh::FVSMSampling>;
#else
#error Unknown lighting policy
#endif

using FGI = GD::TIndirectTraits<false>;
using FLightPath = GD::TLightCullingTraits<false, false>;
using FDefaultResolve = GD::TDeferredLightingTraits<FLightPath, FP, FGI>;
#if MAHO_TEST_SHADOW_MODE == 0
struct FTransport
{
    static constexpr std::array Models{
        FMaterialShadingModel{"Probe",0,"return radiance*s.base*max(dot(s.n,L),0.)/KD_BRDF_PI;",
            "return reflected;",true,"return .25;","return vec4(.2,.1,.05,.8);"}};
};
using FResolve = GD::TDeferredLightingTraits<FLightPath, FP, FGI, FTransport, true, true, true>;
static_assert(FResolve::ResolveVariantCount == 4);
#elif MAHO_TEST_SHADOW_MODE == 3
using FResolve = GD::TDeferredLightingTraits<FLightPath, FP, FGI, FStandardShading, false, false, true>;
#else
using FResolve = FDefaultResolve;
#endif
using FLighting = GD::TLightingRenderFeature<FResolve>;
using FPolicy = TComposeRenderPolicy<RenderPolicyMixins::TMobileTBDRArch, RenderPolicyMixins::THeadlessSurface,
    RenderPolicyMixins::TPruneMaterial, RenderPolicyMixins::TEnableShaderCompiler>;
using FRenderer = TRenderFrameworkWithPolicy<FPolicy>;
static_assert(FDefaultResolve::ResolveVariantCount == (MAHO_TEST_SHADOW_MODE == 0 ? 1 : MAHO_TEST_SHADOW_MODE == 4 ? 3 : 2));
static_assert(FRenderer::SupportsFeature<FLighting>());

bool Clear(FRDGGraphView& Graph, const FRDGRenderTargetBindingSlots& Targets)
{
    return Graph.AddPass("LightingPolicy.Clear", Targets, [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
    {
        return [](const FRDGPassContext&) {};
    });
}

enum class ECase { Unshadowed, Missing, Mismatch, Bound, Sky, Probes, Metal, ReflectedMetal, ProbeOn, ProbeOff, EvenSun, BadSky, BadGrid };

struct FInputs final : IRenderFeature
{
    std::shared_ptr<GD::FScene> Scene = std::make_shared<GD::FScene>();
    GD::FLighting Light;
    ECase Test = ECase::Unshadowed;
    bool Published = false;

    FInputs() { Scene->Snapshot = std::make_shared<Gameplay::FRenderScenePacket>(); }
    std::string_view GetName() const noexcept override { return "LightingPolicy.Input"; }

    bool Publish(const FRenderFrameContext& Ctx) const
    {
        if (Test == ECase::Mismatch)
        {
            // A different policy wrote a valid packet. An optional consumer
            // must reject this graph too, never interpret it as unshadowed.
            struct FOther : FProjectSampling {};
            using FMismatch = Sh::TShadowPipeline<FOther>;
            FOther Other;
            return Other.Bind(Ctx) && FMismatch::Publish(Ctx, std::move(Other));
        }
        if (Test != ECase::Bound) return true;
#if MAHO_TEST_SHADOW_MODE == 0
        return false;
#else
#if MAHO_TEST_SHADOW_MODE == 1 || MAHO_TEST_SHADOW_MODE == 4
        Sh::FCascades Source;
        const std::array<FShaderMatrix4, 1> Matrices{FVertexObjectData::Identity};
        Source.WorldToClip = Matrices;
        Source.Atlas.GraphTexture = Ctx.Builder.CreateTransientTexture({16, 16, 1,
            EPixelFormat::D32_SFloat, U::DepthStencilAttachment | U::Sampled, "LightingPolicy.Atlas"});
        FRDGRenderTargetBindingSlots Targets{};
        Targets.DepthStencil = {Source.Atlas.GraphTexture, ERHILoadOp::Clear, ERHIStoreOp::Store, .25f};
        Sh::FCSMSampling Sampling;
        if (!Clear(Ctx.Builder, Targets) || !Sh::BindSampling(Ctx, Source, Sampling)) return false;
#elif MAHO_TEST_SHADOW_MODE == 2
        using namespace Maho::VirtualShadow;
        FShadowProjection Projection;
        Projection.WorldToShadowUv = FVertexObjectData::Identity;
        Projection.WorldToShadowUv[0] = Projection.WorldToShadowUv[5] = .5f;
        Projection.WorldToShadowUv[12] = Projection.WorldToShadowUv[13] = .5f;
        Projection.ShadowViewToClip = FVertexObjectData::Identity;
        Projection.Meta = {0, 0, 16384, 2};
        std::vector<std::uint32_t> Table(TableStride, 0xc8000000u);
        FVirtualShadows Source{{&Projection, 1}, Table, {}, {}, 1};
        Source.PhysicalPool.GraphTexture = Ctx.Builder.CreateTransientTexture({PageSize, PageSize, 1,
            EPixelFormat::R32_UInt, U::ColorAttachment | U::Sampled, "LightingPolicy.Pool"});
        FRDGRenderTargetBindingSlots Targets{};
        // Integer clear writes the exact reverse-depth bits for 0.75.
        Targets[0] = {Source.PhysicalPool.GraphTexture, ERHILoadOp::Clear, ERHIStoreOp::Store,
            {static_cast<float>(std::bit_cast<std::uint32_t>(.75f)), 0, 0, 0}};
        Sh::FVSMSampling Sampling;
        if (!Clear(Ctx.Builder, Targets) || !Sh::BindSampling(Ctx, Source, Sampling)) return false;
#else
        FProjectSampling Sampling;
        if (!Sampling.Bind(Ctx)) return false;
#endif
        return FP::Publish(Ctx, std::move(Sampling));
#endif
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& View = Ctx.Blackboard->Emplace<GD::FView>();
        View.Scene = Scene;
        View.Sun = {0, 0, 1, 1};
        View.Lighting = &Light;
        Light.bRequireShadows = Test == ECase::Missing || Test == ECase::Bound;
        Ctx.Blackboard->Emplace<GD::FOutput>();
        auto& Main = Ctx.Blackboard->Emplace<FRenderViews>().Main;
        auto& G = Main.GBuffer;
        constexpr auto Usage = U::ColorAttachment | U::Sampled;
        auto& Graph = Ctx.Builder;
        G.BaseColorMetallic = Graph.CreateTransientTexture({Extent.Width, Extent.Height, 1, EPixelFormat::R16G16B16A16_SFloat, Usage, "Policy.Base"});
        G.NormalRoughness = Graph.CreateTransientTexture({Extent.Width, Extent.Height, 1, EPixelFormat::R16G16B16A16_SFloat, Usage, "Policy.Normal"});
        G.SurfaceData = Graph.CreateTransientTexture({Extent.Width, Extent.Height, 1, EPixelFormat::R32G32_UInt, Usage, "Policy.Surface"});
        Main.SceneDepth.Texture = Graph.CreateTransientTexture({Extent.Width, Extent.Height, 1,
            EPixelFormat::D32_SFloat, U::DepthStencilAttachment | U::Sampled, "Policy.Depth"});
        FRDGRenderTargetBindingSlots T{};
        T[0] = {G.BaseColorMetallic, ERHILoadOp::Clear, ERHIStoreOp::Store, {1, 1, 1, 0}};
        T[1] = {G.NormalRoughness, ERHILoadOp::Clear, ERHIStoreOp::Store, {0, 0, 1, .8f}};
        T[2] = {G.SurfaceData, ERHILoadOp::Clear, ERHIStoreOp::Store, {0, 0, 0, 0}};
        T.DepthStencil = {Main.SceneDepth.Texture, ERHILoadOp::Clear, ERHIStoreOp::Store, .5f};
#if MAHO_TEST_SHADOW_MODE == 0
        const auto Signature = MaterialLighting::Signature(FTransport::Models);
        G.ShadingSignature = {Signature.High,Signature.Low};
        Light.Panorama = {};
        Light.DiffuseVolume.reset();
        const auto Solid = [&](unsigned W, unsigned H, float Red)
        {
            const auto Image = Graph.CreateTransientTexture({W,H,1,EPixelFormat::R16G16B16A16_SFloat,Usage,"Policy.Environment"});
            FRDGRenderTargetBindingSlots Target{};
            Target[0] = {Image,ERHILoadOp::Clear,ERHIStoreOp::Store,{Red,0,0,1}};
            if (!Clear(Graph,Target)) Ctx.RequestAbort();
            return Image;
        };
        if (Test == ECase::Sky || Test == ECase::BadSky)
        {
            Light.Panorama = Solid(Test == ECase::Sky ? 8 : 7,4,.25f);
            T.DepthStencil = {Main.SceneDepth.Texture, ERHILoadOp::Clear, ERHIStoreOp::Store, 0.f};
        }
        const bool Metal = Test == ECase::Metal || Test == ECase::ReflectedMetal;
        if (Test == ECase::Probes || Metal || Test == ECase::BadGrid)
        {
            // Four cubical samples along each axis, six faces per X row.
            Light.Panorama = Solid(8,4,.25f);
            Light.DiffuseVolume = GD::FDiffuseVolume{Solid(24,Test == ECase::BadGrid ? 15 : 16,.125f),
                                                     {-2,-2,-2},1,{4,4,4},Test == ECase::ReflectedMetal};
            if (Metal)
            {
                // A white conductor has no diffuse lobe. With no sun and no
                // specular cube the volume is its only possible energy source.
                View.Sun[3] = 0;
                T[0] = {G.BaseColorMetallic, ERHILoadOp::Clear, ERHIStoreOp::Store, {1, 1, 1, 1}};
                T[1] = {G.NormalRoughness, ERHILoadOp::Clear, ERHIStoreOp::Store, {0, 0, 1, .04f}};
            }
            T[2] = {G.SurfaceData,ERHILoadOp::Clear,ERHIStoreOp::Store,{0,float(0xff000000u),0,0}};
        }
        if (Test==ECase::ProbeOn || Test==ECase::ProbeOff || Test==ECase::EvenSun)
        {
            // 0x04000008 is exactly representable as float. Model 8 with
            // AO 4/255 and radiance 8 must read back 32 in the red channel.
            T[2] = {G.SurfaceData,ERHILoadOp::Clear,ERHIStoreOp::Store,{float(7u<<29u),float(0x04000008u),0,0}};
            if (Test!=ECase::EvenSun)
            {
                View.Sun[3] = 0;
                Light.DiffuseVolume = GD::FDiffuseVolume{Solid(24,16,8.f),{-2,-2,-2},1,{4,4,4},Test==ECase::ProbeOn};
            }
        }
#endif
        Published = Clear(Graph, T) && Publish(Ctx);
        if (!Published) Ctx.RequestAbort();
    }
};

struct FReadback final : IRenderFeature
{
    unsigned Records = 0;
    bool Released = false;
    std::string_view GetName() const noexcept override { return "LightingPolicy.Readback"; }
    std::int32_t GetOrder() const noexcept override { return 700; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        return Ctx.RDG->CreateOrResizeRenderTarget(ReadbackTarget, {Extent.Width, Extent.Height, 1,
            EPixelFormat::R8G8B8A8_UNorm, U::TransferDst | U::TransferSrc | U::ColorAttachment, ReadbackTarget});
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        try { Released = Ctx.RDG->DestroyRenderTarget(ReadbackTarget); } catch (...) { Released = false; }
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        ++Records;
        // Lighting must have sealed publication, even if this graph had
        // no shadow producer. Other consumers may still read the packet.
        const FP::FViews* Published = nullptr;
#if MAHO_TEST_SHADOW_MODE == 3
        FProjectSampling Late;
        if (Records == 1 && (!Late.Bind(Ctx) || FP::Publish(Ctx, std::move(Late)))) return Ctx.RequestAbort();
#endif
        if (!FP::Read(*Ctx.Blackboard, Published)) return Ctx.RequestAbort();
        const auto* Views = Ctx.Blackboard->Find<FRenderViews>();
        if (!Views || !Views->Main.SceneColor.Texture.IsValid()) return Ctx.RequestAbort();
        const auto Src = Views->Main.SceneColor.Texture;
        const auto Dst = Ctx.Builder.ImportRenderTarget(ReadbackTarget);
        if (!Ctx.Builder.AddPass("LightingPolicy.Readback", [Src, Dst](IRDGPassBuilder& PB) -> FRDGExecuteFn
        {
            if (!PB.ReadTexture(Src, ERHITextureState::TransferSrc)
                || !PB.WriteTexture(Dst, ERHITextureState::TransferDst)) return {};
            return [Src, Dst](const FRDGPassContext& Exec)
            {
                Exec.CommandList.BlitTexture(Exec.GetRHITexture(Src), Exec.GetRHITexture(Dst), false);
            };
        }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
};

class FLightingPolicyTests final : public FEngineBase
{
    int OnRun() override try
    {
        FInputs Input;
        GD::TGIRenderFeature<FGI> GI;
        GD::TLightCullingRenderFeature<FLightPath> Culling;
        FLighting Lighting;
        FReadback Output;
        FRenderer Renderer;
        const auto R = Lighting.GetRequirements();
        REQUIRE(!R.Material && R.ShaderCompiler && !R.Bindless && !R.MultiDrawIndirect);
#if MAHO_TEST_SHADOW_MODE == 2 || MAHO_TEST_SHADOW_MODE == 4
        REQUIRE(R.MinUniformBufferRange == VirtualShadow::SamplingRows * sizeof(FShaderFloat4));
        REQUIRE(R.MinStorageBufferRange >= VirtualShadow::TableStride * sizeof(std::uint32_t));
        REQUIRE(R.MinTextureDimension2D >= VirtualShadow::PageSize);
#elif MAHO_TEST_SHADOW_MODE == 3
        REQUIRE(R.MinUniformBufferRange == FProjectSampling::Requirements.MinUniformBufferRange);
#else
        REQUIRE(R.MinUniformBufferRange == GPUDriven::LightingShaders::LightingRows * sizeof(FShaderFloat4));
#endif
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent = Extent;
        REQUIRE(Renderer.AttachExternalFeature(&Output) && Renderer.AttachExternalFeature(&Input));
        if (!Renderer.Initialize(WorkerPool(), std::move(Desc)))
            throw std::runtime_error(std::string(Renderer.GetLastError()));
        REQUIRE(!Renderer.GetMaterial() && !Renderer.GetRHI()->HasPresentationSurface());
#if MAHO_TEST_SHADOW_MODE == 3
        // A malformed or throwing project shader must never run at static
        // initialization or leave a partially attached feature behind.
        FProjectSampling::Failure = FProjectSampling::EFailure::Null;
        REQUIRE(!Renderer.AttachExternalFeature(&Lighting) && Renderer.GetFeatureCount() == 2);
        FProjectSampling::Failure = FProjectSampling::EFailure::Exception;
        bool Caught = false;
        try { (void)Renderer.AttachExternalFeature(&Lighting); }
        catch (const std::runtime_error& Error) { Caught = std::string_view(Error.what()) == "Test sampling source"; }
        REQUIRE(Caught && Renderer.GetActiveFeatureCount() == 2);
        FProjectSampling::Failure = FProjectSampling::EFailure::None;
#endif
        REQUIRE(Renderer.AttachExternalFeature(&GI) && Renderer.AttachExternalFeature(&Culling));
        const auto Start = std::chrono::steady_clock::now();
        if (!Renderer.AttachExternalFeature(&Lighting))
            throw std::runtime_error(std::string(Renderer.GetLastError()));
        const auto Attach = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - Start);
        REQUIRE(Renderer.GetActiveFeatureCount() == 5);
        auto Low = Renderer.GetResolvedCaps();
        Low.Raw.MaxUniformBufferRange = R.MinUniformBufferRange - 1;
        REQUIRE(!CheckRenderRequirements(R, Low));

        auto& Tasks = TaskSystem();
        Tasks.Advance(Tasks.Frame() + 1);
        const auto Draw = [&](ECase Test)
        {
            Input.Test = Test;
            Input.Published = false;
            const auto Records = Output.Records;
            const auto Result = Renderer.RenderFrame(Tasks);
            REQUIRE(Input.Published);
            if (Test == ECase::Missing || Test == ECase::Mismatch || Test == ECase::BadSky || Test == ECase::BadGrid)
            {
                REQUIRE(!Result && Output.Records == Records);
                return -1;
            }
            REQUIRE(Result && Renderer.WaitForSubmissions() && Result.GetStatus() == ERDGSubmitStatus::Accepted);
            std::uint32_t W = 0, H = 0;
            std::vector<std::byte> Bytes;
            REQUIRE(Renderer.GetRDG()->ReadbackRenderTarget(ReadbackTarget, Result.Slot, W, H, Bytes));
            REQUIRE(W == Extent.Width && H == Extent.Height && Bytes.size() == W * H * 4);
            const auto Center = ((H / 2) * W + W / 2) * 4;
            REQUIRE(Bytes[Center+3] == std::byte{255});
            return std::to_integer<int>(Bytes[Center]);
        };
        const auto Lit = Draw(ECase::Unshadowed);
        REQUIRE(Lit > 16 && Lit < 250);
        REQUIRE(Draw(ECase::Missing) == -1);
        REQUIRE(Draw(ECase::Mismatch) == -1);
#if MAHO_TEST_SHADOW_MODE == 0
        REQUIRE(Draw(ECase::BadSky) == -1);
        REQUIRE(Draw(ECase::BadGrid) == -1);
        REQUIRE(std::abs(Draw(ECase::Sky)-64) <= 1);
        REQUIRE(std::abs(Draw(ECase::Probes)-Lit-32) <= 2);
        REQUIRE(Draw(ECase::Metal) == 0);
        REQUIRE(std::abs(Draw(ECase::ReflectedMetal)-32) <= 1);
        REQUIRE(std::abs(Draw(ECase::ProbeOn)-32) <= 1);
        REQUIRE(Draw(ECase::ProbeOff)==0);
        // A spatially constant irradiance must survive normalized diffusion.
        REQUIRE(std::abs(Draw(ECase::EvenSun)-81)<=1);
        REQUIRE(Draw(ECase::Metal) == 0);
#endif
#if MAHO_TEST_SHADOW_MODE == 3
        REQUIRE(std::abs(4 * Draw(ECase::Bound) - Lit) <= 3);
#elif MAHO_TEST_SHADOW_MODE != 0
        REQUIRE(Draw(ECase::Bound) == 0);
#endif
        REQUIRE(Draw(ECase::Unshadowed) == Lit);
        // A graph switch can retire old RDG entries after 64 executions.
        // Track that transition separately and require zero churn thereafter.
        const auto Measure = [&](ECase Test)
        {
            Input.Test = Test;
            constexpr std::size_t Warmup = 72, Count = 128;
            std::array<FRDGExecution, Count> Submissions;
            std::size_t LastRetirement = 0;
            std::uint64_t Retired = 0;
            for (std::size_t I = 0; I < Warmup; ++I)
            {
                REQUIRE(Renderer.RenderFrame(Tasks));
                const auto& Pool = Renderer.GetLastCompileStats().Transient;
                const auto Released = Pool.TextureDestroys + Pool.BufferDestroys + Pool.HeapDestroys;
                if (Released) LastRetirement = I + 1;
                Retired += Released;
            }
            REQUIRE(Renderer.WaitForSubmissions());
            const auto Records = Output.Records;
            std::uint64_t Creates = 0, Destroys = 0;
            const auto Begin = std::chrono::steady_clock::now();
            for (auto& Execution : Submissions)
            {
                Execution = Renderer.RenderFrame(Tasks);
                REQUIRE(Execution);
                const auto& Pool = Renderer.GetLastCompileStats().Transient;
                Creates += Pool.TextureCreates + Pool.BufferCreates + Pool.HeapCreates;
                Destroys += Pool.TextureDestroys + Pool.BufferDestroys + Pool.HeapDestroys;
            }
            const auto Elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - Begin);
            REQUIRE(Renderer.WaitForSubmissions() && Output.Records - Records == Count);
            for (const auto& Submission : Submissions) REQUIRE(Submission.GetStatus() == ERDGSubmitStatus::Accepted);
            std::printf("LightingSteady mode=%d shadow=%u warmup=%zu retired=%llu last_retire=%zu "
                        "graphs=%zu schedule_avg_us=%.2f rdg_creates=%llu rdg_destroys=%llu\n",
                MAHO_TEST_SHADOW_MODE, unsigned(Test == ECase::Bound), Warmup,
                static_cast<unsigned long long>(Retired), LastRetirement, Count, Elapsed.count() / Count,
                static_cast<unsigned long long>(Creates), static_cast<unsigned long long>(Destroys));
            REQUIRE(!Creates && !Destroys);
        };
        Measure(ECase::Unshadowed);
        REQUIRE(Draw(ECase::Unshadowed) == Lit);
#if MAHO_TEST_SHADOW_MODE != 0
        Measure(ECase::Bound);
        const auto After = Draw(ECase::Bound);
        REQUIRE(MAHO_TEST_SHADOW_MODE == 3 ? std::abs(4 * After - Lit) <= 3 : After == 0);
#endif
        REQUIRE(Renderer.DetachExternalFeature(&Output) && Output.Released);
        REQUIRE(!Renderer.GetRHI()->GetCounters().ValidationErrors && !Renderer.GetRHI()->GetCounters().ValidationWarnings);
        Renderer.Shutdown();
        std::printf("LightingPolicy mode=%d resolves=%zu attach_us=%.2f unshadowed=%d\n",
            MAHO_TEST_SHADOW_MODE, static_cast<std::size_t>(FResolve::ResolveVariantCount), Attach.count(), Lit);
        return 0;
    }
    catch (const std::exception& E)
    {
        std::fprintf(stderr, "LightingPolicy mode=%d failed: %s\n", MAHO_TEST_SHADOW_MODE, E.what());
        return 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FLightingPolicyTests)
