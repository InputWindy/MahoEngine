// Copyright (c) 2026 Maho Engine contributors.
// Standalone cascaded shadows. No deferred renderer, material service or scene.
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <RenderFramework/RenderFramework.h>
#include <ShadowRenderFeature/CSM.h>
#include "CascadeProjectionTests.h"

#if __has_include(<VirtualShadowMap/Sampling.h>)
#error A CSM-only pipeline must not import virtual shadow sampling headers
#endif

#if __has_include(<GPUDriven/View.h>) || __has_include(<GameplayFramework/GameplayFramework.h>)
#error ShadowFeatureTests must be able to render without GPUDriven or GameplayFramework
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;
constexpr FRHIExtent2D Extent{640, 360};
constexpr std::uint32_t TileSize = 256;
constexpr char Target[] = "ShadowTest.Color";
constexpr char ReceiverPass[] = "ShadowTest.Sample";

#define REQUIRE(Expr) do { if (!(Expr)) throw std::runtime_error( \
    std::string("ShadowFeature line ") + std::to_string(__LINE__) + " failed " #Expr); } while (false)

struct FPolicy : TComposeRenderPolicy<
    RenderPolicyMixins::TMobileTBDRArch, RenderPolicyMixins::THeadlessSurface,
    RenderPolicyMixins::TPruneMaterial, RenderPolicyMixins::TEnableShaderCompiler>
{
    static constexpr bool bUseGpuTimings = true;
};
using FRenderer = TRenderFrameworkWithPolicy<FPolicy>;
using FTraits = Shadow::TCSMTraits<4, TileSize>;
using FSingle = Shadow::TCSMTraits<1, 64>;
using FRequests = Shadow::TShadowRequests<FTraits>;
using FSamplingPolicy = FTraits::FSamplingPolicy;
using FShadowPipeline = Shadow::TShadowPipeline<FSamplingPolicy>;

static_assert(std::is_same_v<FSamplingPolicy, FSingle::FSamplingPolicy>);
static_assert(std::is_same_v<FSamplingPolicy, Shadow::FPrebuiltCSMTraits::FSamplingPolicy>);

static_assert(FTraits::Requirements.MinTextureDimension2D == 512);
static_assert(FSingle::Requirements.MinTextureDimension2D == 64);
static_assert(Shadow::TCSMTraits<2, 512>::Requirements.MinTextureDimension2D == 1024);
static_assert(std::is_same_v<Shadow::TShadowRequests<Shadow::FPrebuiltCSMTraits>::FRequest, Shadow::FCascades>);
static_assert(FTraits::Requirements.MinPushConstantBytes == 8);
static_assert(Shadow::FCascadeDepthPasses::SilhouettePushBytes == 36);

FMaterialSilhouettes TestPrograms()
{
    FMaterialSilhouettes Programs;
    REQUIRE(Programs.Add({"offset.x = time * GetUV(65534).x * GetValue(2).x + (GetUV(0).x - uv0.x);", {}, 1.f}) == 1u);
    return Programs;
}

void CheckShadowRequirements(const FRenderer& Renderer)
{
    auto Caps = Renderer.GetResolvedCaps();
    REQUIRE(CheckRenderRequirements(FTraits::Requirements, Caps));
    const FShadowPipeline::TProducer<FTraits> Animated{TestPrograms()};
    const auto Dynamic = Animated.GetRequirements();
    REQUIRE(Dynamic.MinPushConstantBytes == 36);
    Caps.Raw.MaxPushConstantBytes = 35;
    REQUIRE(!CheckRenderRequirements(Dynamic, Caps));
    REQUIRE(CheckRenderRequirements(FTraits::Requirements, Caps));
    Caps.Raw.MaxPushConstantBytes = 36;
    REQUIRE(CheckRenderRequirements(Dynamic, Caps));
    FMaterialSilhouettes Indexed;
    REQUIRE(Indexed.Add({"offset.x=GetData(3).x*GetUV(37).x;",
        "alpha*=SampleLevel(2,GetUV(37),0.0).a*GetColor(4).x*GetValue(1).x;", 1.f}) == 1);
    const Shadow::FSilhouetteLayout Columns(Indexed);
    REQUIRE(Columns.VertexWords() == 10 && Columns.MaterialWords() == 11);
    const auto Pixel = Columns.Usage.Channels(FMaterialVertexUsage::EStage::Coverage);
    REQUIRE(Pixel.Data.empty() && Pixel.UVs.size() == 1);
    REQUIRE(Columns.Fits(3, 2, 52) && !Columns.Fits(3, 2, 51));
    REQUIRE(!Columns.Fits(UINT32_MAX, UINT32_MAX, UINT64_MAX));
    const FShadowPipeline::TProducer<FTraits> Sampled{Indexed};
    const auto Required = Sampled.GetRequirements();
    REQUIRE(Required.Bindless && Required.MinBindlessTextures && Required.MinStorageBufferRange);
    REQUIRE(!CheckRenderRequirements(Required, Caps));
    Caps.Raw.MaxTextureDimension2D = 511;
    REQUIRE(!CheckRenderRequirements(FTraits::Requirements, Caps));
    REQUIRE(CheckRenderRequirements(FSingle::Requirements, Caps));
    Caps.bUseShaderCompiler = false;
    Caps.Raw.MaxPushConstantBytes = 0;
    REQUIRE(!CheckRenderRequirements(FSingle::Requirements, Caps));
    Caps.Raw.MaxUniformBufferRange = Shadow::CascadeSamplingRows * sizeof(FShaderFloat4);
    REQUIRE(CheckRenderRequirements(Shadow::FPrebuiltCSMTraits::Requirements, Caps));
    --Caps.Raw.MaxUniformBufferRange;
    REQUIRE(!CheckRenderRequirements(Shadow::FPrebuiltCSMTraits::Requirements, Caps));
}

enum class ESource { Live, Clear, Atlas, Both, Missing, Grouped, Interleaved, Distinct };
enum class EProjection { Valid, NonFinite, ZeroW, ZeroX, ZeroY, ParallelXY };
struct FCase
{
    std::size_t Levels = 4;
    ESource Source = ESource::Live;
    float Opacity = 1, Strength = 1;
    bool Capture = false;
    EProjection Projection = EProjection::Valid;
    bool BadRange = false, DepthOnly = false, BadViewCount = false;
    bool Single = false;
    bool LateViews = false;
    bool PrebuiltOnly = false;
    std::uint32_t Program = 0;
    float MaterialTime = 0;
    const FMaterialSilhouettes* Programs = nullptr;
    bool Extended = false;
    std::uint32_t InputRow = 0;

    bool IsGrid() const { return Source == ESource::Grouped || Source == ESource::Interleaved || Source == ESource::Distinct; }
};

// Disjoint light frusta centered at world x = 0,3,6,9. Each sees exactly
// two half-width quads at a distinct Z. The half at positive Y is clear.
struct FCasters
{
    std::array<Shadow::FCascadeVertex, 32> Vertices{};
    std::array<std::uint32_t, 48> Indices{};

    constexpr FCasters()
    {
        for (std::uint32_t I = 0; I < 8; ++I)
        {
            const float X = 3.f * static_cast<float>(I % 4) + (I < 4 ? -1.f : 0.f);
            const float Z = .125f + .25f * static_cast<float>(I % 4);
            const auto V = 4 * I;
            Vertices[V]     = {{X,   -1, Z}, {0, 0}};
            Vertices[V + 1] = {{X+1, -1, Z}, {1, 0}};
            Vertices[V + 2] = {{X+1,  0, Z}, {1, 1}};
            Vertices[V + 3] = {{X,    0, Z}, {0, 1}};
            std::uint32_t J = 6 * I;
            for (auto K : {0u, 1u, 2u, 0u, 2u, 3u}) Indices[J++] = V + K;
        }
    }
};

// Two groups of 256 indexed quads share a single alpha texture. Every
// projection sees a disjoint 16 x 8 grid, one 16 x 5 pixel quad per cell.
// Adjacent columns use low/high alpha cutoffs. The two runs submit identical
// geometry in different orders so only the number of batches changes.
struct FGrid
{
    static constexpr std::uint32_t Half = 256;
    std::array<Shadow::FCascadeVertex, 8 * Half> Vertices{};
    std::array<std::uint32_t, 12 * Half> Indices{};

    FGrid()
    {
        for (std::uint32_t I = 0; I < 2 * Half; ++I)
        {
            const auto Cell = (I % Half) / 4;
            const float X = 3.f * static_cast<float>(I % 4) - 1.f
                          + .125f * static_cast<float>(2 * (Cell % 8) + I / Half);
            const float Y = .625f + static_cast<float>(Cell / 8) * (5.f / 128);
            const float Z = .125f + .25f * static_cast<float>(I % 4);
            const auto V = 4 * I;
            Vertices[V]     = {{X,        Y,           Z}, {.375f, .5f}};
            Vertices[V + 1] = {{X+.125f,  Y,           Z}, {.875f, .5f}};
            Vertices[V + 2] = {{X+.125f,  Y+5.f/128,   Z}, {.875f, .5f}};
            Vertices[V + 3] = {{X,        Y+5.f/128,   Z}, {.375f, .5f}};
            std::uint32_t J = 6 * I;
            for (auto K : {0u, 1u, 2u, 0u, 2u, 3u}) Indices[J++] = V + K;
        }
    }
};

struct FPacket
{
    std::array<FShaderMatrix4, 5> Matrices{};
    std::array<Shadow::FCascadeDraw, 2> Draws{};
    std::vector<Shadow::FCascadeDraw> GridDraws;
    Shadow::FCascadeGeometry Geometry{};
    Shadow::FCSMRequest Request{};
    std::array<const Shadow::FCSMRequest*, 2> Captures{};
};

class FSource final : public IRenderFeature
{
    Shadow::FImage Mask{}, Atlas{};

public:
    std::string_view GetName() const noexcept override { return "ShadowTest.Source"; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        auto Caps = *Ctx.Caps;
        auto Limited = Ctx;
        Limited.Caps = &Caps;
        Caps.Raw.MaxPushConstantBytes = 35;
        std::string Error;
        Shadow::FCascadeDepthPasses Passes;
        REQUIRE(!Passes.Initialize(Limited, Error, TestPrograms()) && !Error.empty());
        auto Invalid = TestPrograms();
        Invalid.Programs.front().MaxDisplacement = 0;
        Error.clear();
        REQUIRE(!Passes.Initialize(Ctx, Error, Invalid) && !Error.empty());
        auto Upload = [&](Shadow::FImage& Image, const auto& Pixels)
        {
            Image.Texture = Ctx.RHI->CreateTexture(Image.Desc);
            return Image.Texture.IsValid()
                && Ctx.RHI->UploadTextureBlocking(Image.Texture, std::as_bytes(std::span(Pixels)));
        };
        constexpr auto Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
        Mask.Desc = {4, 1, 1, ERHIFormat::R8G8B8A8_UNorm, Usage, "ShadowTest.Mask"};
        Atlas.Desc = {8, 8, 1, ERHIFormat::R32_SFloat, Usage, "ShadowTest.Atlas"};
        // Invert RGB relative to alpha to detect sampling the wrong channel.
        constexpr std::array<std::uint8_t, 16> Alpha{255,255,255,0, 255,255,255,0, 0,0,0,255, 0,0,0,255};
        std::array<float, 64> Depth{};
        for (std::size_t I = 0; I < Depth.size(); ++I)
            Depth[I] = .125f + .25f * static_cast<float>((I % 8) / 4 + 2 * (I / 32));
        try
        {
            if (Upload(Mask, Alpha) && Upload(Atlas, Depth)) return true;
        }
        catch (...)
        {
            OnDetach(Ctx);
            throw;
        }
        OnDetach(Ctx);
        return false;
    }

    void OnDeviceFault() noexcept override { Mask = {}; Atlas = {}; }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Atlas.Texture.IsValid()) Ctx.RHI->DestroyTexture(Atlas.Texture);
        if (Mask.Texture.IsValid()) Ctx.RHI->DestroyTexture(Mask.Texture);
        OnDeviceFault();
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto& Test = *static_cast<const FCase*>(Ctx.UserFrameData);
        auto& Graph = Ctx.Builder;
        auto& P = Ctx.Blackboard->Emplace<FPacket>();
        for (std::size_t I = 0; I < P.Matrices.size(); ++I)
        {
            auto& M = P.Matrices[I];
            M[0] = M[5] = M[10] = M[15] = 1;
            M[12] = -3.f * static_cast<float>(I);
        }
        auto& First = P.Matrices.front();
        switch (Test.Projection)
        {
        case EProjection::Valid: break;
        case EProjection::NonFinite: First[10] = std::numeric_limits<float>::quiet_NaN(); break;
        case EProjection::ZeroW: First[15] = 0; break;
        case EProjection::ZeroX: First[0] = 0; break;
        case EProjection::ZeroY: First[5] = 0; break;
        case EProjection::ParallelXY: First[1] = 1; First[5] = 0; break;
        }
        auto& C = P.Request.Cascades;
        P.Request.MaterialTime = Test.MaterialTime;
        C.WorldToClip = std::span(P.Matrices).first(Test.Levels);
        C.Strength = Test.Strength;
        C.NormalOffset = C.OffsetPerLevel = 0;
        if (Test.Source == ESource::Atlas || Test.Source == ESource::Both) C.Atlas = Atlas;
        if (Test.Source == ESource::Live || Test.Source == ESource::Both || Test.IsGrid())
        {
            auto Buffer = [&](const auto& Data, ERHIBufferUsage Usage, std::string_view Name)
            {
                const auto Bytes = std::as_bytes(std::span(Data));
                return Graph.CreateTransientBuffer({Bytes.size(), Usage, ERHIMemoryUsage::CpuToGpu, Name}, Bytes);
            };
            const auto Alpha = Graph.ImportExternalTexture(Mask.Desc.DebugName, Mask.Texture, Mask.Desc);
            REQUIRE(Alpha.IsValid());
            const auto SetGeometry = [&](const auto& Mesh, std::span<const Shadow::FCascadeDraw> Draws)
            {
                P.Geometry = {Buffer(Mesh.Vertices, ERHIBufferUsage::Vertex, "ShadowTest.Vertices"),
                              Buffer(Mesh.Indices, ERHIBufferUsage::Index, "ShadowTest.Indices"), Draws};
            };
            if (Test.IsGrid())
            {
                static const FGrid Grid;
                constexpr auto Half = FGrid::Half;
                const auto Step = Test.Source == ESource::Grouped ? Half : 1u;
                P.GridDraws.reserve(2 * Half / Step);
                for (std::uint32_t I = 0; I < Half; I += Step)
                {
                    // Interleaving can be undone in the depth pass. Distinct
                    // thresholds cannot merge, but the same probes must pass.
                    const float Offset = Test.Source == ESource::Distinct ? float(I)/8192.f : 0.f;
                    P.GridDraws.push_back({6 * I, 6 * Step, Alpha, .25f + Offset, 1});
                    P.GridDraws.push_back({6 * (I + Half), 6 * Step, Alpha, .75f + Offset, 1});
                }
                SetGeometry(Grid, P.GridDraws);
            }
            else
            {
                static constexpr FCasters Mesh;
                P.Draws[0] = {0, 24};
                P.Draws[1] = {24, Test.BadRange ? 27u : 24u, Alpha, .5f, Test.Opacity};
                P.Draws[1].Program = Test.Program;
                P.Draws[1].InputRow = Test.InputRow;
                SetGeometry(Mesh, P.Draws);
                P.Geometry.Silhouettes = Test.Programs;
                if (Test.Extended)
                {
                    // A sparse vertex field plus a three-value row. No
                    // bindless support is enabled on this test profile.
                    constexpr auto N = Mesh.Vertices.size();
                    std::array<float, 2*N + 3*4> Inputs{};
                    for (std::size_t I=0; I<N; ++I) Inputs[2*I] = .5f;
                    Inputs[2*N + 2*4] = 2.f;
                    P.Geometry.ProgramInputs = Buffer(Inputs, ERHIBufferUsage::Storage, "ShadowTest.Inputs");
                    P.Geometry.ProgramVertexCount = static_cast<std::uint32_t>(N);
                    REQUIRE(P.Geometry.ProgramInputs.IsValid());
                }
            }
            REQUIRE(P.Geometry.Vertices.IsValid() && P.Geometry.Indices.IsValid());
            P.Request.Geometry = &P.Geometry;
        }
        if (Test.Source == ESource::Clear) P.Request.Geometry = &P.Geometry;
        if (Test.PrebuiltOnly)
        {
            Ctx.Blackboard->Emplace<Shadow::TShadowRequests<Shadow::FPrebuiltCSMTraits>>().Main = &C;
            return;
        }
        if (Test.Single)
        {
            Ctx.Blackboard->Emplace<Shadow::TShadowRequests<FSingle>>().Main = &P.Request;
            return;
        }
        auto& Requests = Ctx.Blackboard->Emplace<FRequests>();
        if (Test.Capture)
        {
            if (!Test.LateViews)
            {
                auto& Views = Ctx.Blackboard->Emplace<FRenderViews>();
                Views.Captures.resize(Test.BadViewCount ? 1 : 2);
                Views.Captures.back().bDepthOnly = Test.DepthOnly;
            }
            P.Captures[1] = &P.Request;
            Requests.Captures = P.Captures;
        }
        else Requests.Main = &P.Request;
    }
};

// The entire receiver depends only on the output protocol. Exercise the same
// shader for live, precomputed, intentionally cleared and capture-only inputs.
struct FResolve
{
    using FShadows = FSamplingPolicy::FParameters;
    MAHO_BEGIN_PASS_PARAMETERS(FParameters)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
        MAHO_INCLUDE_SHADER_PARAMETERS(FShadows, Shadows)
    MAHO_END_PASS_PARAMETERS()

    static constexpr auto VertexSource = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {
    vec2 p=vec2((gl_VertexIndex<<1)&2, gl_VertexIndex&2);
    gl_Position=vec4(p*2.0-1.0,0.0,1.0);
}
)";
    static inline const auto FragmentSource = std::string("#version 450\n#include <Maho/Parameters.glsl>\n")
        + FSamplingPolicy::Source() + R"glsl(
layout(location=0) out vec4 Color;
void main() {
    ivec2 pixel=ivec2(gl_FragCoord.xy);
    int col=pixel.x%16;
    const vec4 probe=vec4(-.5,.25,.75,1.25);
    vec3 world=vec3(float(3*(col/4))+probe[col%4],-.5,.125*float(pixel.y%9));
    vec3 n=vec3(0,0,1);
    float coverage=SampleDirectionalShadow(world,n,gl_FragCoord.xy);
    float local=SampleLocalShadow(0u,world,gl_FragCoord.xy);
    world.y=.5;
    float opposite=SampleDirectionalShadow(world,n,gl_FragCoord.xy);
    // Two probes per grid cell at UV.x=.5 and .75. Sweep the full depth
    // interval, including equality and a point beyond the light's far plane.
    int cellX=pixel.x%128;
    world.x=3.0*float(cellX/32)-1.0+(float(cellX%32)+.5)/16.0;
    world.y=.625+(float(pixel.y%8)+.5)*(5.0/128.0);
    world.z=.125*float((pixel.y/8)%10);
    float grid=SampleDirectionalShadow(world,n,gl_FragCoord.xy);
    Color=vec4(coverage,local,opposite,grid);
}
)glsl";
};

class FReceiver final : public IRenderFeature
{
    TCompiledShader<FResolve> Shader;
    TGraphicsPipeline<FResolve> Pipeline;

public:
    std::size_t Visits = 0;
    bool ProbeLifetime = false;
    FShadowPipeline::FSampling Prior{};
    std::string_view GetName() const noexcept override { return "ShadowTest.Receiver"; }
    std::int32_t GetOrder() const noexcept override { return 200; }

    bool OnAttach(const FRenderContext& Ctx) override
    {
        if (!Ctx.ShaderCompiler || !Ctx.RDG || Ctx.RDG->HasRenderTarget(Target)) return false;
        std::string Error;
        auto Compiled = Ctx.ShaderCompiler->Compile<FResolve>(Error);
        if (!Compiled)
        {
            std::fprintf(stderr, "Shadow receiver compilation failed: %s\n", Error.c_str());
            return false;
        }
        using U = ERHITextureUsage;
        if (!Ctx.RDG->CreateOrResizeRenderTarget(Target, {Extent.Width, Extent.Height, 1,
            ERHIFormat::R8G8B8A8_UNorm, U::ColorAttachment | U::TransferSrc | U::Sampled, Target})) return false;
        Shader = std::move(Compiled);
        return true;
    }

    void OnDeviceFault() noexcept override { Shader = {}; Pipeline = {}; }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        bool Destroyed = false;
        try { Destroyed = Ctx.RDG->DestroyRenderTarget(Target); }
        catch (...) {}
        if (!Destroyed) std::fputs("ShadowTest target cleanup failed\n", stderr);
        OnDeviceFault();
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        ++Visits;
        auto& Graph = Ctx.Builder;
        const FShadowPipeline::FViews* Views = nullptr;
        REQUIRE(FShadowPipeline::Read(*Ctx.Blackboard, Views));
        if (ProbeLifetime)
        {
            const FShadowPipeline::FViews* Other = nullptr;
            REQUIRE(FShadowPipeline::Read(*Ctx.Blackboard, Other) && Views == Other);
        }
        REQUIRE(Views && Views->Find(0) == &Views->Main);
        const auto& Test = *static_cast<const FCase*>(Ctx.UserFrameData);
        const bool Capture = Test.Capture;
        REQUIRE(Views->Captures.size() == (Capture ? 2u : 0u));
        REQUIRE(!Views->Find(Views->Captures.size() + 1));
        if (Capture)
        {
            REQUIRE(!Views->Main.IsEnabled() && Views->Main.Get<Shadow::FNoShadow>());
            REQUIRE(Views->Main.IsValidFor(Graph) && !Views->Find(1)->IsEnabled());
        }
        if (Test.LateViews)
        {
            REQUIRE(!Ctx.Blackboard->Find<FRenderViews>());
            auto& Published = Ctx.Blackboard->Emplace<FRenderViews>();
            if (Capture)
            {
                Published.Captures.resize(1);
                REQUIRE(!Views->MatchesViews(Published));
                Published.Captures.resize(2);
                Published.Captures.front().bDepthOnly = true; // No shadow requested.
            }
            auto& View = Capture ? Published.Captures.back() : Published.Main;
            View.bDepthOnly = true;
            REQUIRE(!Views->MatchesViews(Published));
            View.bDepthOnly = false;
            REQUIRE(Views->MatchesViews(Published));
        }
        const auto& Sampling = *Views->Find(Capture ? 2 : 0);
        REQUIRE(Sampling.IsEnabled() && Sampling.IsValidFor(Graph));
        // Only test ownership. Never bind a stale graph's resources.
        if (Prior.IsEnabled())
        {
            REQUIRE(!Prior.IsValidFor(Graph));
            const auto* Stale = Prior.Get<FSamplingPolicy>();
            REQUIRE(Stale && !Stale->IsValidFor(Graph));
            FShadowPipeline::FSampling Empty;
            auto Copy = *Stale;
            REQUIRE(!Empty.Set(std::move(Copy), Graph) && !Empty.IsEnabled());
            Prior = {};
        }
        const auto* Packet = Sampling.Get<FSamplingPolicy>();
        REQUIRE(Packet && Packet->IsValidFor(Graph) && !Sampling.Get<Shadow::FNoShadow>());
        if (std::exchange(ProbeLifetime, false))
        {
            Prior = Sampling;
            REQUIRE(!FShadowPipeline::Publish(Ctx, *Packet));
        }
        const auto Atlas = Graph.GetTextureDesc(Packet->GetParameters().CascadeDepth);
        REQUIRE(Atlas);
        if (Test.Source == ESource::Atlas)
            REQUIRE(Atlas->Width == 8 && Atlas->Height == 8 && Atlas->Format == ERHIFormat::R32_SFloat);
        else
        {
            const auto Tile = Test.Single ? 64u : TileSize;
            REQUIRE(Atlas->Width == Tile * (Test.Levels > 1 ? 2u : 1u));
            REQUIRE(Atlas->Height == Tile * (Test.Levels > 2 ? 2u : 1u));
            REQUIRE(Atlas->Format == ERHIFormat::D32_SFloat);
        }
        REQUIRE(!Packet->MatchesLocalLight(1, Shadow::ELocal::Spot, {}, 1));
        if (!Pipeline.IsValid())
        {
            FRHIGraphicsPipelineState Raster{};
            Raster.bDepthTest = Raster.bDepthWrite = false;
            Raster.CullMode = ERHICullMode::None;
            Raster.DebugName = ReceiverPass;
            Pipeline = Ctx.Pipelines.PrepareGraphicsPipeline(Shader, Raster);
            REQUIRE(Pipeline.IsValid());
            Shader = {};
        }
        FResolve::FParameters P{};
        P.Shadows = Packet->GetParameters();
        P.RenderTargets[0] = {Graph.ImportRenderTarget(Target), ERHILoadOp::DontCare, ERHIStoreOp::Store};
        REQUIRE(Graph.AddPass(ReceiverPass, Pipeline, P, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); }));
    }
};

void CheckPixels(FRenderer& Renderer, const FRDGExecution& Result, FCase Test)
{
    REQUIRE(Result.GetStatus() == ERDGSubmitStatus::Accepted);
    std::uint32_t W = 0, H = 0;
    std::vector<std::byte> Rgba;
    REQUIRE(Renderer.GetRDG()->ReadbackRenderTarget(Target, Result.Slot, W, H, Rgba));
    REQUIRE(W == Extent.Width && H == Extent.Height && Rgba.size() == std::size_t{W} * H * 4);

    // Probe every row at both ends of the render target. Columns in each
    // frustum cover opaque, transparent, masked-solid and out-of-range XY.
    for (std::size_t Y = 0; Y < H; ++Y)
    for (std::size_t X = 0; X < W; ++X)
    {
        if (X >= 128 && X < W - 16) continue;
        const auto Level = (X / 4) % 4, Col = X % 4;
        const bool Behind = Level < Test.Levels && Col < 3 && (Y % 9) > 2 * Level + 1;
        const bool Hit = Col == 0 || (Col == 2 && Test.Opacity >= .5f);
        const bool Prebuilt = Test.Source == ESource::Atlas;
        const int Dark = static_cast<int>(std::lround(255 * (1 - Test.Strength)));
        const int Shadowed = Behind ? Dark : 255;
        const auto GridLevel = (X / 32) % 4, DepthStep = (Y / 8) % 10;
        const bool GridBehind = GridLevel < Test.Levels && DepthStep > 2 * GridLevel + 1 && DepthStep <= 8;
        // Low-cutoff cells retain both probes. High-cutoff cells retain only the right one.
        const bool GridHit = Prebuilt || (Test.IsGrid() && X % 4 != 2);
        const std::array<int, 4> Expected{Prebuilt || (Test.Source == ESource::Live && Hit) ? Shadowed : 255,
                                         255, Prebuilt ? Shadowed : 255, GridBehind && GridHit ? Dark : 255};
        for (std::size_t C = 0; C < 4; ++C)
        {
            const int Value = std::to_integer<int>(Rgba[4 * (Y * W + X) + C]);
            if (std::abs(Value - Expected[C]) <= 1) continue;
            std::fprintf(stderr, "CSM levels=%zu source=%u xy=(%zu,%zu) channel=%zu expected=%d actual=%d\n",
                Test.Levels, static_cast<unsigned>(Test.Source), X, Y, C, Expected[C], Value);
            throw std::runtime_error("Unexpected shadow visibility");
        }
    }
}

void CheckCases(FRenderer& Renderer, FReceiver& Receiver, FTaskSystem& Tasks)
{
    // Submit overlapping graphs in a single task frame, mutating the same CPU
    // input. A, B and the next recycled slot must keep their own constants.
    const auto Render = [&](const FCase& Input)
    {
        return Renderer.RenderFrame(Tasks, {.UserFrameData = &Input});
    };
    const auto Check = [&](FCase Input)
    {
        const auto Result = Render(Input);
        REQUIRE(Result && Renderer.WaitForSubmissions());
        CheckPixels(Renderer, Result, Input);
    };
    const FCase First{.Levels = 2, .Opacity = .5f};
    const FCase Second{.Levels = 3, .Opacity = .49f, .Strength = .5f, .Capture = true};
    FCase Packet = First;
    Receiver.ProbeLifetime = true;
    const auto A = Render(Packet);
    REQUIRE(A && Receiver.Prior.IsEnabled());
    Packet = Second;
    const auto B = Render(Packet);
    Packet = {};
    REQUIRE(B && !Receiver.Prior.IsEnabled() && A.Slot != B.Slot && A.GraphId != B.GraphId);
    REQUIRE(Renderer.WaitForSubmissions());
    CheckPixels(Renderer, A, First);
    CheckPixels(Renderer, B, Second);
    Check({.Source = ESource::Clear});
    Check({.Source = ESource::Atlas});
    Check({.Levels = 2, .Source = ESource::Atlas});
    Check({.Levels = 1});
    Check({.Opacity = 0});
    Check({.Strength = 0});
    Check({.LateViews = true});
    Check({.Capture = true, .LateViews = true});

    // Invalid requests must stop declaration before the receiving feature.
    // Include failures after depth declaration as well as early input errors.
    const auto Reject = [&](FCase Bad)
    {
        const auto Visits = Receiver.Visits;
        REQUIRE(!Render(Bad) && Receiver.Visits == Visits);
        Check({});
    };
    for (auto Source : {ESource::Live, ESource::Atlas})
        for (auto Projection : {EProjection::NonFinite, EProjection::ZeroW, EProjection::ZeroX,
                                EProjection::ZeroY, EProjection::ParallelXY})
            Reject({.Source = Source, .Projection = Projection});
    const auto Unexpected = TestPrograms();
    for (const auto& Bad : {
        FCase{.Levels = 0}, FCase{.Levels = 5}, FCase{.Source = ESource::Missing},
        FCase{.Source = ESource::Both}, FCase{.Opacity = -1}, FCase{.Strength = 2},
        FCase{.BadRange = true},
        FCase{.Program = 1}, FCase{.Program = 1, .Programs = &Unexpected},
        FCase{.MaterialTime = std::numeric_limits<float>::quiet_NaN()},
        FCase{.Capture = true, .DepthOnly = true}, FCase{.Capture = true, .BadViewCount = true}})
        Reject(Bad);
}

void Distribution(const char* Name, std::vector<double>& Samples)
{
    if (Samples.empty()) return;
    std::sort(Samples.begin(), Samples.end());
    auto Percentile = [&](std::size_t P) { return Samples[(P * Samples.size() + 99) / 100 - 1]; };
    std::printf(" %s_p50_us=%.2f %s_p95_us=%.2f", Name, Percentile(50), Name, Percentile(95));
}

void Measure(FRenderer& Renderer, FTaskSystem& Tasks, FCase Test, unsigned Warmup)
{
    // Slot reuse is part of CPU cost. Keep receiver resolution fixed across
    // projection-count and draw-order tests. Wait only at batch boundaries.
    const auto Render = [&] { return Renderer.RenderFrame(Tasks, {.UserFrameData = &Test}); };
    Tasks.Advance(Tasks.Frame() + 1);
    for (unsigned I = 0; I < Warmup; ++I) REQUIRE(Render());
    REQUIRE(Renderer.WaitForSubmissions());
    Tasks.Advance(Tasks.Frame() + 1);

    std::array<FRDGExecution, 128> Results;
    std::vector<double> Cpu, Depth, Receiver;
    for (auto* Samples : {&Cpu, &Depth, &Receiver}) Samples->reserve(Results.size());
    std::uint64_t LastGpuGraph = 0, Creates = 0, Destroys = 0, TextureHits = 0, BufferHits = 0;
    const auto Before = Renderer.GetRHI()->GetCounters();
    const auto Start = FClock::now();
    for (auto& Result : Results)
    {
        const auto Begin = FClock::now();
        Result = Render();
        Cpu.push_back(std::chrono::duration<double, std::micro>(FClock::now() - Begin).count());
        REQUIRE(Result);
        const auto& Stats = Renderer.GetLastCompileStats();
        REQUIRE(Stats.ExecutedPassCount >= 2 && Stats.TransientTextureCount >= 1);
        const auto& Pool = Stats.Transient;
        Creates += Pool.TextureCreates + Pool.BufferCreates + Pool.HeapCreates;
        Destroys += Pool.TextureDestroys + Pool.BufferDestroys + Pool.HeapDestroys;
        TextureHits += Pool.TextureReuses;
        BufferHits += Pool.BufferReuses;

        // Hardware timestamps arrive late. Keep only distinct measurements
        // from this batch. Missing timestamps do not represent zero duration.
        const auto& Gpu = Renderer.GetLastGpuTimings();
        if (Gpu.empty() || Gpu.front().GraphId < Results.front().GraphId || Gpu.front().GraphId <= LastGpuGraph)
            continue;
        LastGpuGraph = Gpu.front().GraphId;
        double AtlasUs = 0, SampleUs = 0;
        bool HasAtlas = false, HasSample = false;
        for (const auto& Pass : Gpu)
        {
            REQUIRE(Pass.GraphId == LastGpuGraph && std::isfinite(Pass.DurationMs) && Pass.DurationMs >= 0);
            if (Pass.PassName == ReceiverPass)
            {
                HasSample = true;
                SampleUs += 1000 * Pass.DurationMs;
            }
            else
            {
                HasAtlas = true;
                AtlasUs += 1000 * Pass.DurationMs;
            }
        }
        if (HasAtlas && HasSample && Gpu.size() == Stats.TimedPassCount)
        {
            Depth.push_back(AtlasUs);
            Receiver.push_back(SampleUs);
        }
    }
    const auto Scheduled = FClock::now();
    REQUIRE(Renderer.WaitForSubmissions());
    const auto Joined = FClock::now();
    const auto After = Renderer.GetRHI()->GetCounters();
    for (const auto& Result : Results) REQUIRE(Result.GetStatus() == ERDGSubmitStatus::Accepted);
    const bool Split = Test.Source == ESource::Interleaved || Test.Source == ESource::Distinct;
    const char* Scene = Test.Source == ESource::Distinct ? "distinct" :
        Test.Source == ESource::Interleaved ? "interleaved" : Test.IsGrid() ? "grouped" : "quads";
    const auto Draws = Split ? 2 * FGrid::Half : 2u;
    std::printf("CSM scene=%s input_ranges=%u levels=%zu tile=%u target=%ux%u warmup=%u graphs=%zu"
                " schedule_avg_us=%.2f cpu_tail_us=%.2f"
                " gpu_samples=%zu rdg_creates=%llu rdg_destroys=%llu texture_reuses=%llu buffer_reuses=%llu",
        Scene, Draws, Test.Levels, TileSize, Extent.Width, Extent.Height, Warmup, Results.size(),
        std::chrono::duration<double, std::micro>(Scheduled - Start).count() / static_cast<double>(Results.size()),
        std::chrono::duration<double, std::micro>(Joined - Scheduled).count(), Depth.size(),
        static_cast<unsigned long long>(Creates), static_cast<unsigned long long>(Destroys),
        static_cast<unsigned long long>(TextureHits), static_cast<unsigned long long>(BufferHits));
    Distribution("cpu_render", Cpu);
    Distribution("gpu_atlas", Depth);
    Distribution("gpu_receiver", Receiver);
    std::printf("\n");
    REQUIRE(Before.BlockingUploads == After.BlockingUploads && Before.Readbacks == After.Readbacks);
    REQUIRE(!After.ValidationErrors && !After.ValidationWarnings && !Creates && !Destroys);
    REQUIRE(TextureHits >= Results.size() && BufferHits >= Results.size());
    if (Renderer.GetLastCompileStats().TimedPassCount == Renderer.GetLastCompileStats().ExecutedPassCount)
        REQUIRE(!Depth.empty());
    CheckPixels(Renderer, Results.back(), Test);
}

class FShadowFeatureTests final : public FEngineBase
{
    int OnRun() override try
    {
        FSource Source;
        FShadowPipeline::TProducer<FTraits> Shadows;
        const auto Motion = TestPrograms();
        FMaterialSilhouettes Dissolve;
        REQUIRE(Dissolve.Add({{}, "if (time == 0.0) alpha = 0.0;", 0.f}) == 1u);
        FShadowPipeline::TProducer<FTraits> Moving{Motion}, Fading{Dissolve};
        FShadowPipeline::TProducer<FSingle> Single;
        FShadowPipeline::TProducer<Shadow::FPrebuiltCSMTraits> Prebuilt;
        FReceiver Receiver;
        FRenderer Renderer;
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent = Extent;
        Desc.DebugName = "ShadowFeatureTests";
        // Register in reverse so declaration order must come from features.
        REQUIRE(Renderer.AttachExternalFeature(&Receiver));
        REQUIRE(Renderer.AttachExternalFeature(&Shadows));
        REQUIRE(Renderer.AttachExternalFeature(&Source));
        if (!Renderer.Initialize(WorkerPool(), std::move(Desc)))
            throw std::runtime_error(std::string(Renderer.GetLastError()));
        REQUIRE(Renderer.GetActiveFeatureCount() == 3 && !Renderer.GetMaterial());
        REQUIRE(!Renderer.GetRHI()->HasPresentationSurface() && Renderer.GetRDG()->GetSlotCount() == 2);
        const auto& Caps = Renderer.GetResolvedCaps();
        REQUIRE(!Caps.bBindlessActive && !Caps.bMultiDrawIndirectActive && !Caps.bAsyncComputeActive);
        Maho::Tests::CheckCascadeProjections();
        CheckShadowRequirements(Renderer);
        auto& Tasks = TaskSystem();
        // After changing resource sizes, give both slots enough graphs for
        // previous idle pool entries to retire before measuring steady state.
        Measure(Renderer, Tasks, {.Levels = 1}, 16);
        Measure(Renderer, Tasks, {.Levels = 4}, 144);
        Measure(Renderer, Tasks, {.Source = ESource::Grouped}, 144);
        Measure(Renderer, Tasks, {.Source = ESource::Interleaved}, 16);
        Measure(Renderer, Tasks, {.Source = ESource::Distinct}, 16);
        Tasks.Advance(Tasks.Frame() + 1);
        CheckCases(Renderer, Receiver, Tasks);
        REQUIRE(Renderer.DetachExternalFeature(&Shadows));
        // Same shader types, program id and resources, opposite silhouettes.
        // Detaching and reattaching must not reuse a different program's PSO.
        const auto CheckProgram = [&](bool Shift)
        {
            auto& Producer = Shift ? Moving : Fading;
            REQUIRE(Renderer.AttachExternalFeature(&Producer));
            FCase Case{.Program = 1, .Programs = Shift ? &Dissolve : &Motion};
            const auto Render = [&] { return Renderer.RenderFrame(Tasks, {.UserFrameData = &Case}); };
            REQUIRE(!Render());
            Case.Programs = Shift ? &Motion : &Dissolve;
            Case.Program = 2;
            REQUIRE(!Render());
            Case.Program = 1;
            if (Shift)
            {
                REQUIRE(!Render()); // missing channel storage
                Case.Extended = true;
                Case.InputRow = UINT32_MAX;
                REQUIRE(!Render()); // never wrap a column offset
                Case.InputRow = 0;
            }
            for (const float Time : {0.f, 1.f, 0.f})
            {
                Case.MaterialTime = Time;
                const auto Graph = Render();
                REQUIRE(Graph && Renderer.WaitForSubmissions());
                auto Reference = Case;
                // At t=1 translation moves the masked quad outside its tile.
                // The coverage-only program erases the same quad at t=0.
                if (Shift == (Time == 1.f)) Reference.Opacity = 0;
                CheckPixels(Renderer, Graph, Reference);
            }
            REQUIRE(Renderer.DetachExternalFeature(&Producer));
        };
        CheckProgram(true);
        CheckProgram(false);
        CheckProgram(true);
        // Swap just the policy. The same receiver must work unchanged and
        // requests exceeding this policy's limit must be rejected up front.
        REQUIRE(Renderer.AttachExternalFeature(&Single));
        const auto Visits = Receiver.Visits;
        FCase Input{.Levels = 2, .Single = true};
        REQUIRE(!Renderer.RenderFrame(Tasks, {.UserFrameData = &Input}) && Receiver.Visits == Visits);
        Input.Levels = 1;
        const auto Result = Renderer.RenderFrame(Tasks, {.UserFrameData = &Input});
        REQUIRE(Result && Renderer.WaitForSubmissions());
        CheckPixels(Renderer, Result, Input);
        REQUIRE(Renderer.DetachExternalFeature(&Single));
        REQUIRE(Renderer.AttachExternalFeature(&Prebuilt));
        FCase Atlas{.Source = ESource::Atlas, .PrebuiltOnly = true};
        const auto Sample = Renderer.RenderFrame(Tasks, {.UserFrameData = &Atlas});
        REQUIRE(Sample && Renderer.WaitForSubmissions());
        CheckPixels(Renderer, Sample, Atlas);
        REQUIRE(Renderer.DetachExternalFeature(&Receiver) && !Renderer.GetRDG()->HasRenderTarget(Target));
        REQUIRE(Renderer.DetachExternalFeature(&Prebuilt));
        REQUIRE(Renderer.DetachExternalFeature(&Source) && Renderer.GetFeatureCount() == 0);
        REQUIRE(!Renderer.GetRHI()->GetCounters().ValidationErrors && !Renderer.GetRHI()->GetCounters().ValidationWarnings);
        Renderer.Shutdown();
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr, "Shadow feature test failed: %s\n", Error.what());
        return 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FShadowFeatureTests)
