// Copyright (c) 2026 Maho Engine contributors.
// Full path: C++ schema -> generated shader -> graph -> verified GPU pixels.
#include <EntryPoint.h>
#include <RDG/IRDG.h>
#include <Runtime/EngineBase.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <StreamingCore/InstanceScatter.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>

namespace
{
using namespace Maho;
#define CHECK(Expr) do { if (!(Expr)) { \
    std::fprintf(stderr, "ShaderParameters FAILED at line %d: %s\n", __LINE__, #Expr); \
    throw std::runtime_error(#Expr); } } while (false)

template<class T>
concept CanDrive = requires(T& Device) { Device.ShutdownDevice(); Device.WaitIdle(); };
template<class T>
concept CanRebind = requires(T& Cmd) { Cmd.BindComputePipeline({}); };
static_assert(!CanDrive<IRHIResources> && CanDrive<IRHI>);
static_assert(!CanRebind<FGraphicsPassContext> && !CanRebind<FComputePassContext>);

constexpr FRHIExtent2D Size{37, 19}; // non-multiple on both axes
constexpr auto OutputName = "Parameters.Output";
constexpr auto Usage = ERHITextureUsage::Sampled | ERHITextureUsage::Storage
    | ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
constexpr FRHITextureDesc KTexture{Size.Width, Size.Height, 1, ERHIFormat::R8G8B8A8_UNorm, Usage, "Scratch"};
constexpr FRHITextureDesc Bgra{Size.Width, Size.Height, 1, ERHIFormat::B8G8R8A8_UNorm,
    ERHITextureUsage::Sampled | ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc, "BGRA"};
constexpr FRHITextureDesc DepthStencil{Size.Width, Size.Height, 1, ERHIFormat::D24_UNorm_S8_UInt,
    ERHITextureUsage::DepthStencilAttachment, "DepthStencil"};

struct FFill
{
    static constexpr FShaderGroupSize GroupSize{8, 8, 1};
    static constexpr auto Source = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(p, imageSize(Output)))) return;
    imageStore(Output, p, Params.Color);
})";

    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_WRITE_TEXTURE_2D(Output, R8G8B8A8_UNorm)
        MAHO_SHADER_VALUE(FShaderFloat4, Color)
    MAHO_END_SHADER_PARAMETERS()
};

MAHO_BEGIN_SHADER_PARAMETERS(FView)
    MAHO_SHADER_VALUE(float, ExposureEV)
    MAHO_SHADER_VALUE(FShaderFloat3, Add)
    MAHO_SHADER_VALUE(std::uint32_t, Mask)
MAHO_END_SHADER_PARAMETERS()

struct FExposure
{
    static constexpr FShaderGroupSize GroupSize{8, 8, 1};
    static constexpr auto Source = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(p, imageSize(Output)))) return;
    vec4 c = texelFetch(Input, p, 0);
    if (Params.Mask != 0u) c.rgb = c.rgb * exp2(Params.ExposureEV) + Params.Add;
    imageStore(Output, p, c);
})";

    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(OptimizedOut, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(Input, NearestClamp)
        MAHO_WRITE_TEXTURE_2D(Output, R8G8B8A8_UNorm)
        MAHO_SHARED_PARAMETERS(FView, View)
    MAHO_END_SHADER_PARAMETERS()
};

struct FBlit
{
    static constexpr auto VertexSource = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
})";
    static constexpr auto FragmentSource = R"(#version 450
#include <Maho/Parameters.glsl>
layout(location=0) out vec4 Frag;
void main() {
    Frag = texelFetch(Input, ivec2(gl_FragCoord.xy), 0) * vec4(Params.Tint, 1.0);
})";

    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Input, NearestClamp)
        MAHO_SHADER_VALUE(FShaderFloat3, Tint)
    MAHO_END_SHADER_PARAMETERS()
};

struct FMrt : FBlit
{
    static constexpr auto FragmentSource = R"(#version 450
#include <Maho/Parameters.glsl>
layout(location=0) out vec4 First;
layout(location=1) out vec4 Second;
void main() {
    vec4 c = texelFetch(Input, ivec2(gl_FragCoord.xy), 0) * vec4(Params.Tint, 1.0);
    First = c;
    Second = c.bgra;
})";
};

struct FDepthOnly
{
    static constexpr auto VertexSource = FBlit::VertexSource;
    static constexpr auto FragmentSource = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {})";

    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
    MAHO_END_SHADER_PARAMETERS()
};

struct FSeedPages
{
    static constexpr FShaderGroupSize GroupSize{4, 4, 2};
    static constexpr auto Source = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {
    ivec3 p = ivec3(gl_GlobalInvocationID);
    if (p.z == 0) imageStore(Pages, p.xy, uvec4(0xf1230000u + uint(p.x+4*p.y)));
    imageStore(Clipmap, p, vec4(0.125 + float(p.z) * 0.25));
    imageStore(Tags, p, uvec4(0xe3210000u + uint(p.z)));
})";
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_WRITE_TEXTURE_2D(Pages, R32_UInt)
        MAHO_WRITE_TEXTURE_3D(Clipmap, R32_SFloat)
        MAHO_WRITE_TEXTURE_3D(Tags, R32_UInt)
    MAHO_END_SHADER_PARAMETERS()
};

struct FReducePages
{
    static constexpr FShaderGroupSize GroupSize{2, 2, 1};
    static constexpr auto Source = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    imageStore(Dest, p, imageLoad(Src, 2*p + 1) + 100u);
    ivec3 q = ivec3(p, 1);
    imageStore(Volume, q, imageLoad(Volume, q) * 2.0);
})";
    // Destination first deliberately. Only the source mip has prior contents.
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_WRITE_TEXTURE_2D(Dest, R32_UInt)
        MAHO_READ_TEXTURE_2D(Src, R32_UInt)
        MAHO_READ_WRITE_TEXTURE_3D(Volume, R32_SFloat)
    MAHO_END_SHADER_PARAMETERS()
};

struct FResolvePages
{
    static constexpr auto VertexSource = FBlit::VertexSource;
    static constexpr auto FragmentSource = R"(#version 450
#include <Maho/Parameters.glsl>
layout(location=0) out vec4 Frag;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy) % 2;
    uvec2 id = texelFetch(Visibility, p, 0).xy;
    uint parent = texelFetch(Pages, p, 1).x;
    float sdf = texelFetch(Clipmap, ivec3(p, 1), 0).x;
    uint tag = texelFetch(Tags, ivec3(p, 1), 0).x;
    Frag = vec4(id == uvec2(123, 456) ? 1 : 0,
        parent == 0xf1230000u + uint(105 + 2*p.x + 8*p.y) ? 1 : 0,
        sdf, tag == 0xe3210001u ? 1 : 0);
})";
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_UINT_TEXTURE_2D(Unused, NearestClamp)
        MAHO_SAMPLED_UINT_TEXTURE_2D(Visibility, NearestClamp)
        MAHO_SAMPLED_UINT_TEXTURE_2D(Pages, NearestRepeat)
        MAHO_SAMPLED_TEXTURE_3D(Clipmap, LinearClamp)
        MAHO_SAMPLED_UINT_TEXTURE_3D(Tags, NearestClamp)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()
};

struct FLinearUInt : FDepthOnly
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_UINT_TEXTURE_2D(Invalid, LinearClamp)
    MAHO_END_SHADER_PARAMETERS()
};

MAHO_BEGIN_PASS_PARAMETERS(FBlitPass)
    MAHO_INCLUDE_SHADER_PARAMETERS(FBlit::FParameters, Shader)
    MAHO_RENDER_TARGET_BINDING_SLOTS()
MAHO_END_PASS_PARAMETERS()

MAHO_BEGIN_PASS_PARAMETERS(FDepthPass)
    MAHO_RENDER_TARGET_BINDING_SLOTS()
MAHO_END_PASS_PARAMETERS()

MAHO_BEGIN_PASS_PARAMETERS(FDepthDraws)
    MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_INDEX_BUFFER_16(Indices)
    MAHO_DRAW_LIST(FBlit::FParameters, Batches)
MAHO_END_PASS_PARAMETERS()

FBlitPass BlitTo(FRDGTextureHandle Input, FRDGTextureHandle Output, FShaderFloat3 Tint = {1, 1, 1})
{
    FBlitPass P{};
    P.Shader = {Input, Tint};
    P.RenderTargets[0] = FRDGRenderTargetBinding{Output, ERHILoadOp::Clear};
    return P;
}

constexpr auto Fullscreen = [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); };

struct FCubeCS
{
    static constexpr FShaderGroupSize GroupSize{1, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_CUBE(Sky, NearestClamp)
        MAHO_WRITE_BUFFER(Faces)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 450
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    vec3 d = vec3(0.0);
    d[i / 2] = (i & 1) == 0 ? 1.0 : -1.0;
    Faces[i] = uint(round(textureLod(Sky, d, 0.0).r * 255.0));
}
)glsl";
};

struct FAtomicDepthCS
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER_U64(Samples)
        MAHO_READ_WRITE_BUFFER_U64(DepthId)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_shader_atomic_int64 : require
#include <Maho/Parameters.glsl>
void main() { atomicMax(DepthId[0], Samples[gl_GlobalInvocationID.x]); }
)glsl";
};

struct FStoreDepthCS
{
    static constexpr FShaderGroupSize GroupSize{1, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER_U64(DepthId)
        MAHO_WRITE_BUFFER_U64(Result)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#include <Maho/Parameters.glsl>
void main() { Result[0] = DepthId[0]; }
)glsl";
};

struct FBufferCS
{
    static constexpr FShaderGroupSize GroupSize{1, 1, 1};
    static constexpr auto Source = R"(#version 450
#include <Maho/Parameters.glsl>
void main() {
    Output[0] = Params.Scale * Input[0] + Values[1].x;
})";
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(Values, 2)
        MAHO_READ_BUFFER(Input)
        MAHO_WRITE_BUFFER(Output)
        MAHO_SHADER_VALUE(std::uint32_t, Scale)
    MAHO_END_SHADER_PARAMETERS()
};

static_assert(GetShaderFields<FExposure::FParameters>().size() == 6);
static_assert(GetShaderFields<FBlitPass>().size() == 2);

template<class S>
TCompiledShader<S> Compile(IShaderCompiler& Compiler)
{
    std::string Error;
    auto Program = Compiler.Compile<S>(Error);
    if (!Program) std::fprintf(stderr, "Shader compile failed: %s\n", Error.c_str());
    CHECK(Program && Error.empty());
    return Program;
}

using FPixel = std::array<unsigned char, 4>;

void ExpectPixels(std::span<const std::byte> Pixels, FPixel Color)
{
    CHECK(Pixels.size() == Size.Width * Size.Height * 4);
    for (std::size_t I = 0; I != Pixels.size(); ++I)
    {
        const auto Diff = std::to_integer<int>(Pixels[I]) - Color[I % 4];
        CHECK(Diff >= -1 && Diff <= 1);
    }
}

void ExpectImage(IRDGService& RDG, std::size_t Slot, FPixel Color, std::string_view Name = OutputName)
{
    std::uint32_t Width{}, Height{};
    std::vector<std::byte> Pixels;
    CHECK(RDG.ReadbackRenderTarget(Name, Slot, Width, Height, Pixels));
    CHECK(Width == Size.Width && Height == Size.Height);
    ExpectPixels(Pixels, Color);
}

std::uint64_t CreatedPipelines(IRHI& Device)
{
    FRHIPipelineCacheStats Stats{};
    Device.GetPipelineCacheStats(Stats);
    return Stats.CreatedPipelineCount;
}

class FParametersApp final : public FEngineBase
{
    int OnRun() override
    {
        auto Device = GetRHI();
        auto Resources = GetServiceRegistry().Acquire<IRHIResources>();
        auto Compiler = GetShaderCompiler();
        auto Graphs = GetRDGService();
        if (!Device || !Resources || &Device->ResourceAccess() != &*Resources || !Graphs || !Compiler) return 1;
        FRHIInitDesc Init{};
        Init.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
        if (!Device->Initialize(std::move(Init))) return 1;
        int Result = 1;
        try
        {
            CHECK(Graphs->Initialize(WorkerPool()));
            CHECK(Graphs->CreateOrResizeRenderTarget(OutputName, KTexture));
            TaskSystem().Advance(1);
            Run(*Device, *Compiler, *Graphs);
            CHECK(Graphs->WaitForSubmissions());
            CHECK(Device->WaitIdle() && Device->GetCounters().ValidationErrors == 0);
            Result = 0;
        }
        catch (...) {}
        Graphs->Shutdown();
        Device->ShutdownDevice();
        return Result;
    }

    void Run(IRHI& Device, IShaderCompiler& Compiler, IRDGService& RDG)
    {
        auto& Tasks = TaskSystem();
        auto& Cache = RDG.Pipelines();
        const auto FillProgram = Compile<FFill>(Compiler);
        const auto Fill = Cache.GetOrCreateComputePipeline(FillProgram);
        auto ExposureProgram = Compile<FExposure>(Compiler);
        const auto& Map = ExposureProgram.GetProgram().Bindings;
        CHECK(Map.size() == 6 && !Map[0].Active && Map[1].Active && Map[1].Slot == 0);
        CHECK(Map[3].Offset == 0 && Map[4].Offset == 16 && Map[5].Offset == 28);
        const auto Exposure = Cache.GetOrCreateComputePipeline(ExposureProgram);
        static_assert(!std::is_constructible_v<TCompiledShader<FExposure>, FShaderProgram&&>);
        auto Malformed = ExposureProgram.GetProgram();
        Malformed.Bindings[1].Slot = UINT32_MAX;
        CHECK(!ShaderDetail::ValidateBindings(GetShaderFields<FExposure::FParameters>(), Malformed));
        Malformed = ExposureProgram.GetProgram();
        Malformed.Bindings[4].Active = false;
        CHECK(!ShaderDetail::ValidateBindings(GetShaderFields<FExposure::FParameters>(), Malformed));
        ExposureProgram = {}; // Pipeline and compiled graph own all required state.
        FRHIGraphicsPipelineState Raster{};
        Raster.bDepthTest = Raster.bDepthWrite = false;
        Raster.CullMode = ERHICullMode::None;
        const auto BeforePrepare = CreatedPipelines(Device);
        const auto Blit = Cache.PrepareGraphicsPipeline(Compile<FBlit>(Compiler), Raster);
        CHECK(Exposure.IsValid() && Fill.IsValid() && Blit.IsValid());
        CHECK(RDG.GetCachedPipelineCount() == 0 && CreatedPipelines(Device) == BeforePrepare);

        const auto Execute = [&](FRDGBuilder& Graph)
        {
            const auto Execution = Graph.Execute(Tasks);
            CHECK(Execution && !Graph);
            Tasks.Wait(Execution.Task);
            CHECK(Execution.GetStatus() == ERDGSubmitStatus::Accepted);
            CHECK(Execution.GetSubmitResult().Status == ERHISubmitStatus::Accepted);
            return Execution;
        };

        // The optimized-out texture must not keep its producer or allocation alive.
        // Neither a discarded graph nor a dead raster pass may instantiate a PSO.
        {
            FRDGBuilder Cancelled(RDG);
            const auto Seed = Cancelled.CreateTransientTexture(KTexture);
            CHECK(Cancelled.AddPass("Seed", Fill, FFill::FParameters{Seed, {}}, Dispatch2D(Size)));
            CHECK(Cancelled.AddPass("Cancelled", Blit, BlitTo(Seed, Cancelled.ImportRenderTarget(OutputName)), Fullscreen));
        }
        CHECK(RDG.GetCachedPipelineCount() == 0 && CreatedPipelines(Device) == BeforePrepare);
        {
            FRDGBuilder Graph(RDG);
            const auto Dead = Graph.CreateTransientTexture(KTexture);
            const auto Input = Graph.CreateTransientTexture(KTexture);
            const auto Intermediate = Graph.CreateTransientTexture(KTexture);
            const auto Output = Graph.ImportRenderTarget(OutputName);
            const auto* View = Graph.AllocObject<FView>(FView{1.f, {0, 0.25f, 0}, 1u});
            CHECK(View && Output.IsValid());
            CHECK(Graph.AddPass("Culled", Fill, FFill::FParameters{Dead, {}}, Dispatch2D(Size)));
            FFill::FParameters Params{Input, {0.25f, 0, 0.125f, 1}};
            CHECK(Graph.AddPass("Seed", Fill, Params, Dispatch2D(Size)));
            Params.Color = {}; // Mutating the source cannot affect frozen values.
            CHECK(Graph.AddPass("Exposure", Exposure, FExposure::FParameters{Dead, Input, Intermediate, View},
                Dispatch2D(Size), ERDGPassFlags::AsyncCompute));
            auto BlitParams = BlitTo(Intermediate, Output, {1, 1, 0.5f});
            CHECK(Graph.AddPass("Blit", Blit, BlitParams, Fullscreen));
            BlitParams.RenderTargets = {}; // The pass owns its frozen bindings.
            CHECK(Graph.AddPass("Dead BGRA", Blit, BlitTo(Input, Graph.CreateTransientTexture(Bgra)), Fullscreen));
            CHECK(RDG.GetCachedPipelineCount() == 0 && CreatedPipelines(Device) == BeforePrepare);
            const auto Execution = Execute(Graph);
            CHECK(RDG.GetCachedPipelineCount() == 1 && CreatedPipelines(Device) == BeforePrepare + 1);
            FRDGGraphInspectSnapshot Snapshot;
            CHECK(RDG.GetLastCompiledGraphSnapshot(Snapshot));
            CHECK(Snapshot.Stats.CulledPassCount == 2 && Snapshot.Stats.ExecutedPassCount == 3);
            CHECK(Snapshot.Passes.size() == 5 && !Snapshot.Passes[0].bAlive && !Snapshot.Passes[4].bAlive);
            CHECK(Snapshot.Passes[2].Dependencies == std::vector<std::uint32_t>{1});
            CHECK(Snapshot.Passes[3].Dependencies == std::vector<std::uint32_t>{2});
            ExpectImage(RDG, Execution.Slot, {128, 64, 32, 255});
        }
        MeasurePasses(Device, RDG, Fill, Exposure, Blit);
        ParallelBlits(Device, RDG, Fill, Blit);
        // Dynamic setup can still reach the caller's slots through an alias.
        // Validate, declare and record the same pre-setup snapshot.
        {
            FRDGBuilder Graph(RDG);
            FRDGRenderTargetBindingSlots Slots{};
            Slots[0] = FRDGRenderTargetBinding{Graph.ImportRenderTarget(OutputName), ERHILoadOp::Clear,
                ERHIStoreOp::Store, {0.25f, 0.5f, 1, 1}};
            auto& Alias = Slots[0];
            CHECK(Graph.AddPass("Frozen dynamic clear", Slots,
                [&Alias](IRDGPassBuilder&, const FRHIRenderTargetLayout& Layout) -> FRDGExecuteFn
                {
                    CHECK(Layout.ColorAttachmentCount == 1 && Layout.ColorFormats[0] == KTexture.Format);
                    Alias.Clear = {1, 0, 0, 1};
                    return [](const FRDGPassContext& Ctx)
                    {
                        CHECK(Ctx.ViewportExtent == Size);
                        Ctx.CommandList.SetViewport(0, 0, static_cast<float>(Ctx.ViewportExtent.Width),
                            static_cast<float>(Ctx.ViewportExtent.Height));
                    };
                }));
            CHECK(Slots[0].Clear.R == 1);
            const auto Execution = Execute(Graph);
            ExpectImage(RDG, Execution.Slot, {64, 128, 255, 255});
        }
        // Swapping MRT slots changes the ordered format key. Reverting the order
        // with fresh handles and different load/clear state must reuse the PSO.
        {
            constexpr auto SecondName = "Parameters.BGRA";
            CHECK(RDG.CreateOrResizeRenderTarget(SecondName, Bgra));
            const auto Before = CreatedPipelines(Device);
            const auto Cached = RDG.GetCachedPipelineCount();
            const auto Mrt = Cache.PrepareGraphicsPipeline(Compile<FMrt>(Compiler), Raster);
            CHECK(Mrt.IsValid());
            for (unsigned Round = 0; Round < 3; ++Round)
            {
                FRDGBuilder Graph(RDG);
                const auto Source = Graph.CreateTransientTexture(KTexture);
                CHECK(Graph.AddPass("Seed MRT", Fill, FFill::FParameters{Source, {1, 0.5f, 0, 1}}, Dispatch2D(Size)));
                const bool Swap = Round == 1;
                const auto First = Swap ? SecondName : OutputName;
                const auto Second = Swap ? OutputName : SecondName;
                auto P = BlitTo(Source, Graph.ImportRenderTarget(First));
                P.RenderTargets[1] = FRDGRenderTargetBinding{Graph.ImportRenderTarget(Second), ERHILoadOp::Clear};
                if (Round == 2)
                {
                    P.RenderTargets[0].Load = ERHILoadOp::DontCare;
                    P.RenderTargets[1].Clear = {1, 1, 1, 1};
                }
                const auto Layout = Graph.GetRenderTargetLayout(P.RenderTargets);
                CHECK(Layout && Layout->ColorAttachmentCount == 2
                    && Layout->ColorFormats[0] == (Swap ? Bgra.Format : KTexture.Format)
                    && Layout->ColorFormats[1] == (Swap ? KTexture.Format : Bgra.Format));
                CHECK(Graph.AddPass("Two targets", Mrt, P, Fullscreen));
                CHECK(CreatedPipelines(Device) == Before + Round);
                const auto Execution = Execute(Graph);
                const auto NewPipelines = Round ? 2u : 1u;
                CHECK(CreatedPipelines(Device) == Before + NewPipelines
                    && RDG.GetCachedPipelineCount() == Cached + NewPipelines);
                ExpectImage(RDG, Execution.Slot, {255, 128, 0, 255}, First);
                ExpectImage(RDG, Execution.Slot, {0, 128, 255, 255}, Second);
            }
            CHECK(RDG.DestroyRenderTarget(SecondName));
        }
        // Read exactly mip 1 / layer 2. Neither a draw nor an MSAA resolve
        // into the base view could satisfy this transfer.
        {
            constexpr FRHITextureDesc Array{2 * Size.Width + 1, 2 * Size.Height + 1, 2, KTexture.Format,
                ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc, "Slices",
                1, 3, ERHITextureDimension::Texture2DArray};
            constexpr FRHIBufferDesc Readback{Size.Width * Size.Height * 4, ERHIBufferUsage::TransferDst,
                ERHIMemoryUsage::GpuToCpu, "Slice readback"};
            const auto Before = CreatedPipelines(Device);
            const auto Cached = RDG.GetCachedPipelineCount();
            for (unsigned Round = 0; Round < 3; ++Round)
            {
                const bool Resolve = Round != 0;
                if (Resolve && !(Device.GetCapabilities().SupportedSampleCountsMask & 4u)) break;
                FRDGBuilder Graph(RDG);
                const auto Source = Graph.CreateTransientTexture(KTexture);
                const auto Target = Graph.CreateTransientTexture(Array);
                const FShaderFloat4 Color{0.25f, 0.5f, Resolve ? 1.f : 0.f, 1};
                CHECK(Graph.AddPass("Seed slice", Fill, FFill::FParameters{Source, Color}, Dispatch2D(Size)));
                auto P = BlitTo(Source, Target);
                auto& Binding = P.RenderTargets[0];
                if (Resolve)
                {
                    auto Multisample = KTexture;
                    Multisample.Usage = ERHITextureUsage::ColorAttachment;
                    Multisample.SampleCount = ERHISampleCount::Count4;
                    Binding.Texture = Graph.CreateTransientTexture(Multisample);
                    Binding.Store = Round == 1 ? ERHIStoreOp::DontCare : ERHIStoreOp::Store;
                    Binding.ResolveTexture = Target;
                    Binding.ResolveMipLevel = 1;
                    Binding.ResolveArrayLayer = 2;
                }
                else
                {
                    Binding.MipLevel = 1;
                    Binding.ArrayLayer = 2;
                }
                const auto Layout = Graph.GetRenderTargetLayout(P.RenderTargets);
                CHECK(Layout && Layout->ColorAttachmentCount == 1 && Layout->ColorFormats[0] == KTexture.Format
                    && Layout->SampleCount == (Resolve ? ERHISampleCount::Count4 : ERHISampleCount::Count1));
                CHECK(Graph.AddPass("Draw slice", Blit, P, Fullscreen));
                const auto Buffer = Device.CreateBuffer(Readback);
                CHECK(Buffer.IsValid());
                const auto Out = Graph.ImportExternalBuffer("Readback", Buffer, Readback, ERHIBufferState::Undefined);
                CHECK(Graph.AddPass("Copy slice", [Target, Out](IRDGPassBuilder& Pass) -> FRDGExecuteFn
                {
                    CHECK(Pass.ReadTexture(Target, ERHITextureState::TransferSrc));
                    CHECK(Pass.WriteBuffer(Out, ERHIBufferState::TransferDst));
                    return [Target, Out](const FRDGPassContext& Ctx)
                    {
                        Ctx.CommandList.CopyTextureToBuffer(Ctx.GetRHITexture(Target), Ctx.GetRHIBuffer(Out),
                            {.MipLevel = 1, .BaseArrayLayer = 2});
                    };
                }));
                Execute(Graph);
                CHECK(Device.WaitIdle());
                std::array<std::byte, Readback.SizeBytes> Pixels{};
                const bool Read = Device.ReadbackBuffer(Buffer, Pixels);
                Device.DestroyBuffer(Buffer);
                CHECK(Read);
                ExpectPixels(Pixels, Resolve ? FPixel{64, 128, 255, 255} : FPixel{64, 128, 0, 255});
                CHECK(CreatedPipelines(Device) == Before + (Resolve ? 1 : 0)
                    && RDG.GetCachedPipelineCount() == Cached + (Resolve ? 1 : 0));
                FRDGGraphInspectSnapshot Snapshot;
                CHECK(RDG.GetLastCompiledGraphSnapshot(Snapshot) && Snapshot.Passes.size() == 3);
                CHECK(Snapshot.Passes[2].Dependencies == std::vector<std::uint32_t>{1});
            }
        }
        // A single depth texture can be both a read-only attachment and a
        // sampled input. Verify both declaration orders, including per-draw reads.
        {
            auto State = Raster;
            State.bDepthTest = State.bStencilTest = true;
            State.DepthCompareOp = ERHICompareOp::Always;
            State.StencilFront.CompareOp = State.StencilBack.CompareOp = ERHICompareOp::Equal;
            const auto Program = Compile<FBlit>(Compiler);
            const auto Read = Cache.PrepareGraphicsPipeline(Program, State);
            CHECK(Read.IsValid() && !State.WritesDepthStencil());
            State.StencilFront.PassOp = ERHIStencilOp::Replace;
            const auto Write = Cache.PrepareGraphicsPipeline(Program, State);
            CHECK(Write.IsValid() && State.WritesDepthStencil());
            State.StencilFront.WriteMask = 0;
            CHECK(!State.WritesDepthStencil());
            const auto Clear = Cache.PrepareGraphicsPipeline(Compile<FDepthOnly>(Compiler), Raster);
            CHECK(Clear.IsValid());
            // The prepared state owns its vertex input. Later edits to caller
            // storage must not repair a duplicate binding behind RDG's back.
            std::array<FRHIVertexBinding, 2> Vertices{{{0, 8}, {0, 8}}};
            auto InvalidState = Raster;
            InvalidState.VertexBindings = Vertices;
            const auto InvalidVertex = Cache.PrepareGraphicsPipeline(Program, InvalidState);
            CHECK(InvalidVertex.IsValid());
            Vertices[1].Binding = 1;
            const auto BeforeDepth = CreatedPipelines(Device);
            for (unsigned Case = 0; Case < 4; ++Case)
            {
                if (Case == 1)
                {
                    // Reuse Read before and after an incompatible layout. A
                    // failed stencil request must not overwrite its last success.
                    const auto Cached = RDG.GetCachedPipelineCount();
                    for (const auto* Pipeline : {&Read, &InvalidVertex})
                    {
                        FRDGBuilder Invalid(RDG);
                        const auto Source = Invalid.CreateTransientTexture(KTexture);
                        CHECK(Invalid.AddPass("Seed", Fill, FFill::FParameters{Source, {}}, Dispatch2D(Size)));
                        const auto P = BlitTo(Source, Invalid.ImportRenderTarget(OutputName));
                        CHECK(Invalid.AddPass("Rejected PSO", *Pipeline, P, Fullscreen));
                        CHECK(!Invalid.HasBuildError() && !Invalid.Execute(Tasks));
                        CHECK(RDG.GetCachedPipelineCount() == Cached && CreatedPipelines(Device) == BeforeDepth + 2);
                    }
                }
                FRDGBuilder Graph(RDG);
                auto Desc = DepthStencil;
                if (Case != 3) Desc.Usage = Desc.Usage | ERHITextureUsage::Sampled;
                const auto Tex = Graph.CreateTransientTexture(Desc);
                FDepthPass Init{};
                Init.RenderTargets.DepthStencil = FRDGDepthStencilBinding{Tex, ERHILoadOp::Clear,
                    ERHIStoreOp::Store, 0.5f, ERHILoadOp::Clear, ERHIStoreOp::Store, 7};
                CHECK(Graph.AddPass("ClearDepth", Clear, Init, [](FGraphicsPassContext&) {}));
                auto Params = BlitTo(Tex, Graph.ImportRenderTarget(OutputName));
                Params.RenderTargets.DepthStencil = FRDGDepthStencilBinding{.Texture = Tex,
                    .StencilLoad = ERHILoadOp::Load, .ReadOnly = true};
                if (Case == 1)
                {
                    const std::array<std::uint16_t, 3> Indices{0, 1, 2};
                    const auto Index = Graph.CreateTransientBuffer({sizeof(Indices), ERHIBufferUsage::Index,
                        ERHIMemoryUsage::CpuToGpu, "Indices16"}, std::as_bytes(std::span(Indices)));
                    CHECK(Graph.AddPass("ReadDraw", Read, FDepthDraws{Params.RenderTargets, Index, {Params.Shader}},
                        [](FGraphicsPassContext& Cmd, const FDepthDraws& P)
                        {
                            Cmd.BindDrawParameters(P.Batches.front());
                            Cmd.SetStencilReference(7);
                            Cmd.DrawIndexed(3);
                        }));
                }
                else
                {
                    const bool Valid = Graph.AddPass("Read", Case == 2 ? Write : Read, Params,
                        [](FGraphicsPassContext& Cmd) { Cmd.SetStencilReference(7); Cmd.Draw(3); });
                    if (Case > 1)
                    {
                        CHECK(!Valid && Graph.HasBuildError());
                        continue;
                    }
                    CHECK(Valid);
                }
                const auto Execution = Graph.Execute(Tasks);
                CHECK(Execution);
                Tasks.Wait(Execution.Task);
                const auto Failure = Execution.GetFailure();
                if (Failure.RecordingError == ERHIRecordingError::Unsupported)
                {
                    CHECK(!Device.GetCapabilities().bNativeRenderingScopes
                        && Failure.Stage == ERDGFailureStage::Recording && Failure.PassIndex == 1);
                    CHECK(Execution.GetSubmitResult().Status == ERHISubmitStatus::NotSubmitted);
                    CHECK(!RDG.WaitForSubmissions());
                    continue;
                }
                CHECK(Execution.GetStatus() == ERDGSubmitStatus::Accepted);
                ExpectImage(RDG, Execution.Slot, {128, 0, 0, 255});
            }
            CHECK(CreatedPipelines(Device) == BeforeDepth + 2); // Depth-only and sampled depth + color.
        }
        // Schema / handle / ownership errors must fail admission, with no device work.
        {
            FRDGBuilder Other(RDG);
            const auto Foreign = Other.CreateTransientTexture(KTexture);
            const auto* OtherView = Other.AllocObject<FView>();
            for (int Case = 0; Case != 7; ++Case)
            {
                FRDGBuilder Graph(RDG);
                const auto A = Graph.CreateTransientTexture(KTexture);
                auto Bad = KTexture;
                Bad.Format = ERHIFormat::R16G16B16A16_SFloat;
                if (Case == 5) Bad = KTexture, Bad.Usage = ERHITextureUsage::Sampled;
                FExposure::FParameters P{{}, A, Graph.ImportRenderTarget(OutputName), Graph.AllocObject<FView>()};
                if (Case == 0) P.Input = Foreign;
                if (Case == 1) P.Input = {};
                if (Case == 2) P.Output = A;
                if (Case == 3) P.View = nullptr;
                if (Case == 4 || Case == 5) P.Output = Graph.CreateTransientTexture(Bad);
                if (Case == 6)
                {
                    for (unsigned I = 0; I < 48; ++I) CHECK(Graph.AllocObject<FView>());
                    CHECK(Graph.AddPass("Own snapshot", Exposure, P, Dispatch2D(Size)));
                    P.View = OtherView;
                }
                CHECK(!Graph.AddPass("Invalid", Exposure, P, Dispatch2D(Size)));
                CHECK(Graph.HasBuildError() && !Graph.Execute(Tasks));
            }
        }
        {
            const auto Before = CreatedPipelines(Device);
            const auto Cached = RDG.GetCachedPipelineCount();
            FRDGBuilder Other(RDG);
            const auto Foreign = Other.CreateTransientTexture(KTexture);
            auto Small = KTexture;
            --Small.Height;
            auto Sampled = KTexture;
            Sampled.Usage = ERHITextureUsage::Sampled;
            auto Multi = KTexture;
            Multi.Usage = ERHITextureUsage::ColorAttachment;
            Multi.SampleCount = ERHISampleCount::Count4;
            const auto Reject = [&](std::string_view Name, auto Edit)
            {
                FRDGBuilder Graph(RDG);
                const auto Texture = [&](const FRHITextureDesc& Desc) { return Graph.CreateTransientTexture(Desc); };
                auto P = BlitTo(Texture(KTexture), Graph.ImportRenderTarget(OutputName));
                Edit(P.RenderTargets, Texture);
                CHECK(!Graph.GetRenderTargetLayout(P.RenderTargets) && !Graph.HasBuildError());
                const bool Added = Graph.AddPass(Name, Blit, P, Fullscreen);
                if (Added) std::fprintf(stderr, "Accepted invalid attachment in %.*s\n", static_cast<int>(Name.size()), Name.data());
                CHECK(!Added && Graph.HasBuildError() && !Graph.Execute(Tasks));
            };
            Reject("No targets", [](auto& T, auto) { T = {}; });
            Reject("Gap", [](auto& T, auto) { T[1] = T[0]; T[0] = {}; });
            Reject("Duplicate", [](auto& T, auto) { T[1] = T[0]; });
            Reject("Foreign", [&](auto& T, auto) { T[0].Texture = Foreign; });
            Reject("Sampled only", [&](auto& T, auto Make) { T[0].Texture = Make(Sampled); });
            Reject("Sampled transient", [](auto& T, auto Make)
            {
                auto D = KTexture;
                D.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled | ERHITextureUsage::Transient;
                T[0].Texture = Make(D);
            });
            Reject("Conflicting attachment usage", [](auto& T, auto Make)
            {
                auto D = KTexture;
                D.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::DepthStencilAttachment;
                T[0].Texture = Make(D);
            });
            Reject("Depth as color", [](auto& T, auto Make) { T[0].Texture = Make(DepthStencil); });
            Reject("Color as depth", [](auto& T, auto Make) { T.DepthStencil.Texture = Make(KTexture); });
            Reject("MRT extent", [&](auto& T, auto Make) { T[1].Texture = Make(Small); });
            Reject("MRT samples", [&](auto& T, auto Make) { T[1].Texture = Make(Multi); });
            Reject("Color mip", [](auto& T, auto) { T[0].MipLevel = UINT32_MAX; });
            Reject("Impossible mip chain", [](auto& T, auto Make)
            {
                auto Tiny = KTexture;
                Tiny.Width = Tiny.Height = 1;
                Tiny.MipLevels = 2;
                T[0].Texture = Make(Tiny);
                T[0].MipLevel = 1;
            });
            Reject("Color layer", [](auto& T, auto) { T[0].ArrayLayer = 1; });
            Reject("Depth mip", [](auto& T, auto Make)
            {
                T.DepthStencil.Texture = Make(DepthStencil);
                T.DepthStencil.MipLevel = 1;
            });
            Reject("Read-only clear", [](auto& T, auto Make)
            {
                T.DepthStencil = FRDGDepthStencilBinding{.Texture = Make(DepthStencil),
                    .StencilLoad = ERHILoadOp::Clear, .ReadOnly = true};
            });
            Reject("Single-sample resolve", [](auto& T, auto Make) { T[0].ResolveTexture = Make(KTexture); });
            Reject("Resolve format", [&](auto& T, auto Make)
            {
                T[0].Texture = Make(Multi);
                T[0].ResolveTexture = Make(Bgra);
            });
            Reject("Resolve extent", [&](auto& T, auto Make)
            {
                T[0].Texture = Make(Multi);
                T[0].ResolveTexture = Make(Small);
            });
            Reject("Resolve layer", [&](auto& T, auto Make)
            {
                T[0].Texture = Make(Multi);
                T[0].ResolveTexture = Make(KTexture);
                T[0].ResolveArrayLayer = 1;
            });
            CHECK(RDG.GetCachedPipelineCount() == Cached && CreatedPipelines(Device) == Before);
        }
        // Integer clear validation is descriptor-only. Do not allocate the
        // targets or submit a floating-point shader against an integer format.
        for (const auto Format : {ERHIFormat::R32_UInt, ERHIFormat::R32G32_UInt})
        {
            FRDGBuilder Graph(RDG);
            FRDGRenderTargetBindingSlots Slots{};
            auto& Color = Slots[0];
            Color.Texture = Graph.CreateTransientTexture({1, 1, 1, Format, ERHITextureUsage::ColorAttachment, "UInt"});
            Color.Load = ERHILoadOp::Clear;
            Color.Clear.R = 4294967040.0f; // Largest binary32 value below 2^32.
            CHECK(Graph.GetRenderTargetLayout(Slots));
            for (float Value : {-1.f, std::numeric_limits<float>::quiet_NaN(), 4294967296.0f})
            {
                Color.Clear.R = Value;
                Color.Load = ERHILoadOp::Clear;
                CHECK(!Graph.GetRenderTargetLayout(Slots));
                Color.Load = ERHILoadOp::Load;
                CHECK(Graph.GetRenderTargetLayout(Slots));
                Color.Load = ERHILoadOp::DontCare;
                CHECK(Graph.GetRenderTargetLayout(Slots));
            }
            CHECK(!Graph.HasBuildError());
        }
        {
            const auto Sample = Cache.GetOrCreateComputePipeline(Compile<FCubeCS>(Compiler));
            CHECK(Sample.IsValid());
            const FRHIBufferDesc Desc{24, ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc,
                ERHIMemoryUsage::GpuOnly, "CubeSamples"};
            const auto Result = Device.CreateBuffer(Desc);
            CHECK(Result.IsValid());
            for (unsigned Layers : {0u, 1u, 6u})
            {
                FRDGBuilder Graph(RDG);
                constexpr std::array<std::uint32_t, 6> Tags{17, 32, 45, 68, 99, 203};
                const auto Input = Graph.CreateTransientBuffer({24, ERHIBufferUsage::TransferSrc,
                    ERHIMemoryUsage::CpuToGpu, "FaceTags"}, std::as_bytes(std::span(Tags)));
                const auto Image = Graph.CreateTransientTexture({1, 1, 1, ERHIFormat::R8G8B8A8_UNorm,
                    ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst, "Sky", 1, Layers ? Layers : 1,
                    Layers ? ERHITextureDimension::TextureCube : ERHITextureDimension::Texture2D});
                const auto Out = Graph.ImportExternalBuffer("CubeSamples", Result, Desc, ERHIBufferState::Undefined);
                CHECK(Graph.AddPass("UploadFaces", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
                {
                    if (!P.ReadBuffer(Input, ERHIBufferState::TransferSrc)
                        || !P.WriteTexture(Image, ERHITextureState::TransferDst)) return {};
                    return [=](const FRDGPassContext& C)
                    {
                        FRHITextureCopyRegion Region{};
                        Region.LayerCount = 6;
                        C.CommandList.CopyBufferToTexture(C.GetRHIBuffer(Input), C.GetRHITexture(Image), Region);
                    };
                }));
                const bool Added = Graph.AddPass("ReadFaces", Sample, FCubeCS::FParameters{Image, Out},
                    Dispatch2D({6, 1}), ERDGPassFlags::NeverCull);
                if (!Layers) { CHECK(!Added && Graph.HasBuildError()); continue; }
                CHECK(Added);
                Execute(Graph);
                CHECK(Device.WaitIdle());
                std::array<std::uint32_t, 6> Actual{};
                CHECK(Device.ReadbackBuffer(Result, std::as_writable_bytes(std::span(Actual))));
                CHECK(Actual == Tags);
            }
            Device.DestroyBuffer(Result);
        }
        {
            using namespace Streaming;
            const auto Scatter = Cache.GetOrCreateComputePipeline(Compile<FInstanceScatter>(Compiler));
            CHECK(Scatter.IsValid());
            FUnifiedInstanceTable Table;
            FUnifiedInstanceDesc Instance{};
            std::vector<FUnifiedInstanceHandle> Live;
            for (unsigned I = 0; I < 4096; ++I)
            {
                Instance.CustomData[4] = Instance.Center[0] = float(I + 1);
                Live.push_back(Table.AddInstance(Instance));
                CHECK(Live.back().IsValid());
            }
            constexpr auto UsageMask = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc;
            const FRHIBufferDesc BoundsDesc{4096 * 32, UsageMask, ERHIMemoryUsage::GpuOnly, "Bounds"};
            const FRHIBufferDesc MetaDesc{4096 * 64, UsageMask, ERHIMemoryUsage::GpuOnly, "Meta"};
            const auto Bounds = Device.CreateBuffer(BoundsDesc);
            const auto Meta = Device.CreateBuffer(MetaDesc);
            const auto User = Device.CreateBuffer(MetaDesc);
            CHECK(Bounds.IsValid() && Meta.IsValid() && User.IsValid());
            for (unsigned Iter = 0; Iter < 2; ++Iter)
            {
                if (Iter)
                {
                    Instance.Center[0] = Instance.CustomData[4] = 9000;
                    CHECK(Table.UpdateInstance(Live[0], Instance) && Table.RemoveInstance(Live[127]));
                    CHECK(Table.GetPendingUploadBytes() == 2 * KUnifiedInstanceScatterBytesPerRow);
                }
                FRDGBuilder Graph(RDG);
                const auto A = Graph.ImportExternalBuffer("Bounds", Bounds, BoundsDesc);
                const auto B = Graph.ImportExternalBuffer("Meta", Meta, MetaDesc);
                const auto C = Graph.ImportExternalBuffer("Custom", User, MetaDesc);
                auto Limited = Device.GetCapabilities();
                Limited.MaxComputeWorkGroupCount[0] = 0;
                CHECK(!RecordInstanceScatter(Graph, Scatter, Limited, Table, {A,B,C}, EUpload::Dirty));
                Limited = Device.GetCapabilities();
                Limited.MaxStorageBufferRange = 128;
                CHECK(!RecordInstanceScatter(Graph, Scatter, Limited, Table, {A,B,C}, EUpload::Dirty));
                CHECK(!RecordInstanceScatter(Graph, Scatter, Device.GetCapabilities(), Table, {A,A,C}, EUpload::Dirty));
                CHECK(RecordInstanceScatter(Graph, Scatter, Device.GetCapabilities(), Table, {A,B,C}, Iter ? EUpload::Dirty : EUpload::Full));
                Execute(Graph);
                Table.ClearDirty();
                CHECK(Device.WaitIdle());
                std::vector<FUnifiedInstanceBoundsGpu> Actual(4096);
                std::vector<FUnifiedInstanceCustomDataGpu> Custom(4096);
                CHECK(Device.ReadbackBuffer(Bounds, std::as_writable_bytes(std::span(Actual))));
                CHECK(Device.ReadbackBuffer(User, std::as_writable_bytes(std::span(Custom))));
                for (unsigned I = 0; I < Actual.size(); ++I)
                {
                    const float Value = Iter && I == 0 ? 9000.f : Iter && I == 127 ? 0.f : float(I + 1);
                    CHECK(Actual[I].CenterRadius[0] == Value && Custom[I].Data[4] == Value);
                }
            }
            Device.DestroyBuffer(User);
            Device.DestroyBuffer(Meta);
            Device.DestroyBuffer(Bounds);
        }
        if (Device.GetCapabilities().bShaderBufferInt64Atomics)
        {
            const auto Sort = Cache.GetOrCreateComputePipeline(Compile<FAtomicDepthCS>(Compiler));
            const auto Store = Cache.GetOrCreateComputePipeline(Compile<FStoreDepthCS>(Compiler));
            CHECK(Sort.IsValid() && Store.IsValid());
            const FRHIBufferDesc Desc{8, ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc,
                ERHIMemoryUsage::GpuOnly, "Selected"};
            const auto Result = Device.CreateBuffer(Desc);
            CHECK(Result.IsValid());
            for (const auto BufferBytes : {4u, 12u, 8u})
            {
                FRDGBuilder Graph(RDG);
                std::array<std::uint64_t, 64> Pairs{};
                for (std::uint64_t I = 0; I < Pairs.size(); ++I) Pairs[I] = ((I % 7) << 32) | I;
                const auto Bytes = std::as_bytes(std::span(Pairs));
                const auto Source = Graph.CreateTransientBuffer({Bytes.size(), ERHIBufferUsage::Storage,
                    ERHIMemoryUsage::CpuToGpu, "Pairs"}, Bytes);
                const auto Winner = Graph.CreateTransientBuffer({BufferBytes, ERHIBufferUsage::Storage,
                    ERHIMemoryUsage::CpuToGpu, "Winner"}, Bytes.first(BufferBytes));
                const bool Added = Graph.AddPass("DepthId", Sort, FAtomicDepthCS::FParameters{Source, Winner},
                    Dispatch2D({64, 1}));
                if (BufferBytes != 8)
                {
                    CHECK(!Added && Graph.HasBuildError());
                    continue;
                }
                const auto Out = Graph.ImportExternalBuffer("Selected", Result, Desc, ERHIBufferState::Undefined);
                CHECK(Added && Graph.AddPass("Selected", Store, FStoreDepthCS::FParameters{Winner, Out},
                    Dispatch2D({1, 1}), ERDGPassFlags::NeverCull));
                Execute(Graph);
                CHECK(Device.WaitIdle());
                std::uint64_t Actual = 0;
                CHECK(Device.ReadbackBuffer(Result, std::as_writable_bytes(std::span(&Actual, 1))));
                CHECK(Actual == ((6ull << 32) | 62u));
            }
            Device.DestroyBuffer(Result);
        }
        {
            const auto Pipeline = Cache.GetOrCreateComputePipeline(Compile<FBufferCS>(Compiler));
            CHECK(Pipeline.IsValid());
            const auto Result = Device.CreateBuffer({16, ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc,
                ERHIMemoryUsage::GpuOnly, "Result"});
            CHECK(Result.IsValid());
            for (int Bad = 4; Bad >= 0; --Bad)
            {
                FRDGBuilder Graph(RDG);
                const std::array<std::uint32_t, 8> Data{7, 1, 1, 0, 7, 0, 0, 0};
                const auto Bytes = std::as_bytes(std::span(Data));
                const auto Values = Graph.CreateTransientBuffer({32, ERHIBufferUsage::Uniform,
                    ERHIMemoryUsage::CpuToGpu, "Uniform"}, Bytes);
                const auto Input = Graph.CreateTransientBuffer({32, ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect,
                    ERHIMemoryUsage::CpuToGpu, "Input"}, Bytes);
                const auto Out = Graph.ImportExternalBuffer("Output", Result,
                    {16, ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::GpuOnly, "Output"},
                    ERHIBufferState::Undefined);
                if (Bad == 4)
                {
                    auto Short = Graph.CreateTransientBuffer({16, ERHIBufferUsage::Uniform,
                        ERHIMemoryUsage::CpuToGpu, "Short"}, Bytes.first(16));
                    CHECK(!Graph.AddPass("Short UBO", Pipeline, FBufferCS::FParameters{Short, Input, Out, 5},
                        Dispatch2D({1, 1})));
                    CHECK(Graph.HasBuildError());
                    continue;
                }
                CHECK(Graph.AddPass("Compute", Pipeline, FBufferCS::FParameters{Values, Input, Out, 5},
                    [Bad](FComputePassContext& Cmd, const FBufferCS::FParameters& Params)
                    {
                        if (Bad == 1) Cmd.DispatchIndirect(Params.Input); // Missing IndirectRead
                        else if (Bad != 2)
                        {
                            Cmd.DispatchThreads(1);
                            if (Bad == 3) Cmd.DispatchThreads(1);
                        }
                    }));
                if (Bad)
                {
                    const auto Execution = Graph.Execute(Tasks);
                    CHECK(Execution);
                    Tasks.Wait(Execution.Task);
                    CHECK(Execution.GetFailure().Stage == ERDGFailureStage::Recording);
                    CHECK(!RDG.WaitForSubmissions());
                }
                else
                {
                    Execute(Graph);
                    CHECK(Device.WaitIdle());
                    std::uint32_t Actual = 0;
                    CHECK(Device.ReadbackBuffer(Result, std::as_writable_bytes(std::span(&Actual, 1))));
                    CHECK(Actual == 42);
                }
            }
            Device.DestroyBuffer(Result);

            // The compute path also writes mapped readback memory directly. No
            // staging copy is allowed to mask a missing host-read dependency.
            const FRHIBufferDesc MappedDesc{16, ERHIBufferUsage::Storage, ERHIMemoryUsage::GpuToCpu, "Mapped"};
            const auto Mapped = Device.CreateBuffer(MappedDesc);
            CHECK(Mapped.IsValid());
            const auto Readbacks = Device.GetCounters().Readbacks;
            FRDGBuilder Graph(RDG);
            const auto Out = Graph.ImportExternalBuffer("Mapped", Mapped, MappedDesc, ERHIBufferState::Undefined);
            const std::array<std::uint32_t, 8> Data{5, 0, 0, 0, 9, 0, 0, 0};
            const auto Values = Graph.CreateTransientBuffer({32, ERHIBufferUsage::Uniform,
                ERHIMemoryUsage::CpuToGpu, "Values"}, std::as_bytes(std::span(Data)));
            const auto In = Graph.CreateTransientBuffer({32, ERHIBufferUsage::Storage,
                ERHIMemoryUsage::CpuToGpu, "In"}, std::as_bytes(std::span(Data)));
            CHECK(Graph.AddPass("Direct", Pipeline, FBufferCS::FParameters{Values, In, Out, 11},
                Dispatch2D({1, 1}), ERDGPassFlags::AsyncCompute));
            Execute(Graph);
            CHECK(Device.WaitIdle());
            std::uint32_t Actual = 0;
            CHECK(Device.ReadbackBuffer(Mapped, std::as_writable_bytes(std::span(&Actual, 1))));
            CHECK(Actual == 64 && Device.GetCounters().Readbacks == Readbacks);
            Device.DestroyBuffer(Mapped);
        }

        TestImageBindings(Compiler, RDG, Raster, Blit);
        CHECK(RDG.WaitForSubmissions());
        RDG.Shutdown();
        CHECK(RDG.Initialize(WorkerPool()));
        {
            FRDGBuilder Old(RDG);
            auto P = BlitTo(Old.CreateTransientTexture(KTexture), Old.CreateTransientTexture(KTexture));
            CHECK(!Old.AddPass("Old graphics pipeline", Blit, P, Fullscreen));
            CHECK(Old.HasBuildError() && RDG.GetCachedPipelineCount() == 0);
        }
        FRDGBuilder AfterRestart(RDG);
        CHECK(!AfterRestart.AddPass("Old pipeline", Fill, FFill::FParameters{AfterRestart.CreateTransientTexture(KTexture), {}},
            Dispatch2D(Size)));
        CHECK(AfterRestart.HasBuildError());
    }

    void TestImageBindings(IShaderCompiler& Compiler, IRDGService& RDG,
        const FRHIGraphicsPipelineState& Raster, const TGraphicsPipeline<FBlit>& Blit)
    {
        std::string Error;
        CHECK(!Compiler.Compile<FLinearUInt>(Error) && Error.find("Invalid") != std::string::npos);
        auto& Cache = RDG.Pipelines();
        const auto Seed = Cache.GetOrCreateComputePipeline(Compile<FSeedPages>(Compiler));
        const auto Reduce = Cache.GetOrCreateComputePipeline(Compile<FReducePages>(Compiler));
        const auto Program = Compile<FResolvePages>(Compiler);
        const auto& Bindings = Program.GetProgram().Bindings;
        CHECK(Bindings.size() == 5 && !Bindings[0].Active);
        for (unsigned I = 1; I < Bindings.size(); ++I)
            CHECK(Bindings[I].Active && Bindings[I].Slot == I - 1);
        const auto Resolve = Cache.PrepareGraphicsPipeline(Program, Raster);
        CHECK(Seed.IsValid() && Reduce.IsValid() && Resolve.IsValid());

        constexpr auto RW = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
        constexpr FRHITextureDesc PageDesc{4, 4, 2, ERHIFormat::R32_UInt, RW, "Pages"};
        constexpr FRHITextureDesc ClipDesc{4, 4, 1, ERHIFormat::R32_SFloat, RW, "Clipmap",
            2, 1, ERHITextureDimension::Texture3D};
        constexpr FRHITextureDesc TagDesc{4, 4, 1, ERHIFormat::R32_UInt, RW, "Tags",
            2, 1, ERHITextureDimension::Texture3D};
        constexpr FRHITextureDesc VisDesc{4, 4, 1, ERHIFormat::R32G32_UInt,
            ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled, "Visibility"};
        constexpr auto Dispatch = [](FComputePassContext& Cmd) { Cmd.DispatchThreads(2, 2); };
        {
            FRDGBuilder Graph(RDG);
            const auto Pages = Graph.CreateTransientTexture(PageDesc);
            const auto Clip = Graph.CreateTransientTexture(ClipDesc);
            const auto Tags = Graph.CreateTransientTexture(TagDesc);
            const auto Vis = Graph.CreateTransientTexture(VisDesc);
            FRDGRenderTargetBindingSlots Targets{};
            Targets[0] = {Vis, ERHILoadOp::Clear, ERHIStoreOp::Store, {123, 456, 0, 0}};
            CHECK(Graph.AddPass("Visibility", Targets,
                [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
                { return [](const FRDGPassContext&) {}; }));
            CHECK(Graph.AddPass("Seed pages", Seed, FSeedPages::FParameters{Pages, Clip, Tags},
                [](FComputePassContext& Cmd) { Cmd.DispatchThreads(4, 4, 2); }));
            FReducePages::FParameters Mips{{Pages, 1}, {Pages, 0}, Clip};
            CHECK(Graph.AddPass("Reduce mip", Reduce, Mips, Dispatch));
            Mips.Dest.MipLevel = 0; // The binding was frozen at declaration.
            FResolvePages::FParameters P{{}, Vis, Pages, Clip, Tags, {}};
            P.RenderTargets[0] = {Graph.ImportRenderTarget(OutputName), ERHILoadOp::DontCare};
            CHECK(Graph.AddPass("Resolve pages", Resolve, P, Fullscreen));
            const auto Execution = Graph.Execute(TaskSystem());
            CHECK(Execution);
            TaskSystem().Wait(Execution.Task);
            CHECK(Execution.GetStatus() == ERDGSubmitStatus::Accepted);
            ExpectImage(RDG, Execution.Slot, {255, 255, 191, 255});
        }

        for (unsigned Case = 0; Case < 6; ++Case)
        {
            FRDGBuilder Bad(RDG);
            const auto Pages = Bad.CreateTransientTexture(PageDesc);
            const auto Clip = Bad.CreateTransientTexture(ClipDesc);
            const auto Tags = Bad.CreateTransientTexture(TagDesc);
            if (Case <= 2)
            {
                FReducePages::FParameters P{{Pages, 1}, Pages, Clip};
                if (Case == 0) P.Dest.MipLevel = 2;
                if (Case == 1) P.Src.MipLevel = 1; // Same writable subresource twice.
                if (Case == 2) P.Src = Tags; // Same format, wrong dimension.
                CHECK(!Bad.AddPass("Bad storage", Reduce, P, Dispatch));
            }
            else if (Case == 3)
                CHECK(!Bad.AddPass("Integer as float", Blit,
                    BlitTo(Pages, Bad.ImportRenderTarget(OutputName)), Fullscreen));
            else
            {
                FResolvePages::FParameters P{{}, Pages, Pages, Clip, Tags, {}};
                if (Case == 4) P.Visibility = Bad.CreateTransientTexture(KTexture);
                if (Case == 5) P.Tags = Pages;
                P.RenderTargets[0] = {Bad.ImportRenderTarget(OutputName), ERHILoadOp::DontCare};
                CHECK(!Bad.AddPass("Bad sampler", Resolve, P, Fullscreen));
            }
            CHECK(Bad.HasBuildError());
        }
    }

    // Workers share the same prepared pipeline, but each owns one graph.
    // The driver alone selects variants by executing the surviving graphs.
    void ParallelBlits(IRHI& Device, IRDGService& RDG, const TComputePipeline<FFill>& Fill,
        const TGraphicsPipeline<FBlit>& Blit)
    {
        auto& Tasks = TaskSystem();
        constexpr std::size_t Count = 24;
        constexpr auto BgraName = "Parameters.ParallelBGRA";
        constexpr auto Name = [BgraName](std::size_t I) { return I % 2 ? BgraName : OutputName; };
        constexpr auto Marker = [](std::size_t I) { return static_cast<unsigned char>((I + 1) * 8); };
        CHECK(RDG.CreateOrResizeRenderTarget(BgraName, Bgra));
        const auto Before = CreatedPipelines(Device);
        const auto Cached = RDG.GetCachedPipelineCount();
        std::array<FRDGBuilder, Count> Drafts{};
        const auto Build = Tasks.ParallelFor("Parameters.BuildBlits", Count, 1, [&](FTaskBuilder&)
        {
            return [&](std::size_t First, std::size_t End)
            {
                for (auto I = First; I < End; ++I)
                {
                    FRDGBuilder Graph(RDG);
                    const auto Source = Graph.CreateTransientTexture(KTexture);
                    const auto Output = Graph.ImportRenderTarget(Name(I));
                    const FShaderFloat4 Color{Marker(I) / 255.f, 0.25f, 1, 1};
                    if (!Graph.AddPass("Parallel seed", Fill, FFill::FParameters{Source, Color}, Dispatch2D(Size))
                        || !Graph.AddPass("Shared blit", Blit, BlitTo(Source, Output), Fullscreen)) continue;
                    Drafts[I] = std::move(Graph);
                }
            };
        });
        CHECK(Build.IsValid());
        Tasks.Wait(Build);
        CHECK(CreatedPipelines(Device) == Before && RDG.GetCachedPipelineCount() == Cached);
        for (std::size_t I = 0; I < Count; ++I)
        {
            auto& Graph = Drafts[I];
            CHECK(Graph && !Graph.HasBuildError());
            if (I % 5 == 2) // Cancel both formats among valid submissions.
            {
                const auto Epoch = Device.GetCurrentFrameEpoch();
                Graph.Abort();
                CHECK(!Graph && !Graph.Execute(Tasks) && Device.GetCurrentFrameEpoch() == Epoch);
                continue;
            }
            const auto Id = Graph.GetGraphId();
            const auto Execution = Graph.Execute(Tasks);
            CHECK(Execution && Execution.GraphId == Id);
            Tasks.Wait(Execution.Task);
            CHECK(Execution.GetStatus() == ERDGSubmitStatus::Accepted);
            ExpectImage(RDG, Execution.Slot, {Marker(I), 64, 255, 255}, Name(I));
        }
        CHECK(CreatedPipelines(Device) == Before && RDG.GetCachedPipelineCount() == Cached);
        CHECK(RDG.DestroyRenderTarget(BgraName));
    }

    // Exercise both shared compute parameters and late graphics PSO selection.
    // Time 128 AddPass calls separately from graph setup, seed and submission wait.
    void MeasurePasses(IRHI& Device, IRDGService& RDG, const TComputePipeline<FFill>& Fill,
        const TComputePipeline<FExposure>& Exposure, const TGraphicsPipeline<FBlit>& Blit)
    {
        auto& Tasks = TaskSystem();
        constexpr auto PassCount = 128u;
        const auto PipelineCount = RDG.GetCachedComputePipelineCount();
        const auto Warmup = 2 * RDG.GetSlotCount();
        constexpr std::size_t Measured = 32;
        using Clock = std::chrono::steady_clock;
        for (bool Graphics : {false, true})
        {
            // RGBA8 is already cached. Only the first BGRA8 pass needs a second PSO.
            const auto ExpectedCreated = CreatedPipelines(Device) + (Graphics ? 1 : 0);
            const auto ExpectedCached = RDG.GetCachedPipelineCount() + (Graphics ? 1 : 0);
            std::array<double, Measured> BuildUs{}, AddPassUs{}, ExecuteUs{};
            std::size_t LastSlot = 0;
            for (std::size_t Round = 0; Round < Warmup + Measured; ++Round)
            {
                const auto Before = Clock::now();
                FRDGBuilder Graph(RDG);
                LastSlot = Graph.GetSlot();
                const auto A = Graph.CreateTransientTexture(KTexture);
                const auto B = Graph.CreateTransientTexture(Graphics ? Bgra : KTexture);
                const auto Out = Graph.ImportRenderTarget(OutputName);
                const auto* View = Graphics ? nullptr : Graph.AllocObject<FView>(FView{0, {}, 1});
                CHECK(Graph.AddPass("Seed", Fill, FFill::FParameters{A, {1, 0.5f, 0, 1}}, Dispatch2D(Size)));
                const auto BeginPasses = Clock::now();
                for (unsigned I = 0; I < PassCount; ++I)
                {
                    const auto Src = I % 2 ? B : A;
                    const auto Dst = I + 1 == PassCount ? Out : (I % 2 ? A : B);
                    if (Graphics)
                        CHECK(Graph.AddPass("Raster", Blit, BlitTo(Src, Dst), Fullscreen));
                    else
                        CHECK(Graph.AddPass("Filter", Exposure, FExposure::FParameters{{}, Src, Dst, View}, Dispatch2D(Size)));
                }
                const auto Ready = Clock::now();
                const auto Execution = Graph.Execute(Tasks);
                const auto Submitted = Clock::now();
                CHECK(Execution);
                Tasks.Wait(Execution.Task);
                CHECK(Execution.GetStatus() == ERDGSubmitStatus::Accepted);
                CHECK(RDG.GetCachedComputePipelineCount() == PipelineCount
                    && RDG.GetCachedPipelineCount() == ExpectedCached && CreatedPipelines(Device) == ExpectedCreated);
                if (Round < Warmup) continue;
                const auto Stats = RDG.GetLastCompileStats();
                CHECK(Stats.ExecutedPassCount == PassCount + 1 && Stats.Transient.TextureCreates == 0
                    && Stats.Transient.TextureDestroys == 0 && Stats.Transient.TextureReuses == 2);
                using Microseconds = std::chrono::duration<double, std::micro>;
                BuildUs[Round - Warmup] = Microseconds(Ready - Before).count();
                AddPassUs[Round - Warmup] = Microseconds(Ready - BeginPasses).count();
                ExecuteUs[Round - Warmup] = Microseconds(Submitted - Ready).count();
            }
            ExpectImage(RDG, LastSlot, {255, 128, 0, 255});
            std::sort(BuildUs.begin(), BuildUs.end());
            std::sort(AddPassUs.begin(), AddPassUs.end());
            std::sort(ExecuteUs.begin(), ExecuteUs.end());
            constexpr auto P50 = (Measured * 50 + 99) / 100 - 1;
            constexpr auto P95 = (Measured * 95 + 99) / 100 - 1;
            std::printf("ShaderParameters: mode=%s passes=%u samples=%zu build_us_p50=%.2f p95=%.2f "
                "add_pass_count=%u add_pass_us_p50=%.2f p95=%.2f execute_us_p50=%.2f p95=%.2f "
                "creates=0 destroys=0 texture_reuses=2 pso_creates=0\n",
                Graphics ? "graphics" : "compute", PassCount + 1, Measured, BuildUs[P50], BuildUs[P95],
                PassCount, AddPassUs[P50], AddPassUs[P95], ExecuteUs[P50], ExecuteUs[P95]);
        }
    }
};
} // namespace
MAHO_IMPLEMENT_ENGINE(FParametersApp)
