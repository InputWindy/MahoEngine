// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <MaterialResolveRenderFeature/VisibilityBuffer.h>
#include "VisibilityResolve.h"
#include "VisibilityShade.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho::GPUDriven
{
using namespace VisibilityDetail;
namespace
{
using U = ERHIBufferUsage;
using T = ERHITextureUsage;
using B = ERHIBufferState;
const FQuantizedGPUSceneFactory Factory;
const FResolveTemplate Resolve;

FRDGBufferHandle Storage(FRDGGraphView& Graph, std::string_view Name, std::uint64_t Bytes, U Other)
{
    return Graph.CreateTransientBuffer({Bytes, U::Storage | Other, ERHIMemoryUsage::GpuOnly, Name});
}

FRDGBufferHandle PreparePrograms(const FRenderFrameContext& Context, const FView& View,
                                 const FVisibilityInputs& Inputs)
{
    const auto& Settings = *View.Visibility;
    const auto& Materials = View.Scene->Materials;
    const auto& Programs = Settings.Programs;
    const auto MaxWords = std::min<std::uint64_t>(UINT32_MAX, Context.Caps->Raw.MaxStorageBufferRange / 4);
    if (!MaxWords || Programs.size() > (MaxWords - 1) / 12 || Programs.size() > Materials.size()
        || (!Programs.empty() && Inputs.MaterialRows.size() != Materials.size())) return {};
    std::vector<std::uint32_t> Words(1 + Programs.size() * 12);
    Words.front() = static_cast<std::uint32_t>(Programs.size());
    if (!Programs.empty())
    {
        std::unordered_map<FAssetGuid, std::uint32_t, FAssetGuidHasher> Rows;
        Rows.reserve(Materials.size());
        for (std::size_t I = 0; I < Materials.size(); ++I) Rows.emplace(Materials[I], Inputs.MaterialRows[I]);
        std::vector<std::pair<std::uint32_t, const FProgrammableMaterial*>> Sorted;
        Sorted.reserve(Programs.size());
        for (const auto& Program : Programs)
        {
            const auto It = Rows.find(Program.Material);
            if (It == Rows.end()) return {};
            Sorted.emplace_back(It->second, &Program);
        }
        std::ranges::sort(Sorted, {}, [](const auto& P) { return P.first; });
        const auto Bits = [](float F) { return std::bit_cast<std::uint32_t>(F); };
        const auto Finite = [](float F) { return std::isfinite(F); };
        for (std::size_t I = 0; I < Sorted.size(); ++I)
        {
            const auto& P = *Sorted[I].second;
            const auto& W = P.Wind;
            const auto& D = P.Direction;
            const float Length = std::hypot(D[0], D[1], D[2]);
            const float Phase = W[3] + Settings.TimeSeconds * W[2];
            if ((I && Sorted[I - 1].first == Sorted[I].first)
                || !std::ranges::all_of(W, Finite) || !Finite(Phase) || !Finite(Length) || Length < 1.e-8f
                || !(P.AlphaClip >= 0 && P.AlphaClip <= 1)
                || P.Mask.size() != std::uint64_t{P.Width} * P.Height
                || (P.Mask.empty() && (P.Width || P.Height || P.AlphaClip > 0))
                || P.Mask.size() > UINT32_MAX || (P.Mask.size() + 3ull) / 4 > MaxWords - Words.size()) return {};
            const auto J = 1u + I * 12;
            Words[J] = Sorted[I].first;
            Words[J+1] = P.Width;
            Words[J+2] = P.Height;
            Words[J+3] = static_cast<std::uint32_t>(Words.size());
            Words[J+4] = Bits(W[0]);
            Words[J+5] = Bits(W[1]);
            Words[J+6] = Bits(W[2]);
            Words[J+7] = Bits(Phase);
            for (std::size_t Axis = 0; Axis < 3; ++Axis) Words[J+8+Axis] = Bits(D[Axis] / Length);
            Words[J+11] = Bits(P.AlphaClip);
            const auto Start = Words.size();
            Words.resize(Start + (P.Mask.size() + 3) / 4);
            for (std::size_t K = 0; K < P.Mask.size(); ++K)
                Words[Start + K / 4] |= std::uint32_t{P.Mask[K]} << ((K & 3u) * 8u);
        }
    }
    const auto Bytes = std::as_bytes(std::span(Words));
    return Context.Builder.CreateTransientBuffer({Bytes.size(), U::Storage, ERHIMemoryUsage::CpuToGpu,
        "GPUDriven.ProgrammableRaster"}, Bytes);
}

bool ResolveTiles(const FRenderFrameContext& Context, const FView& View, const FVisibilityInputs& Inputs,
                  const FOutput& Output, const FGPUSceneVertexParameters& Pool, FRDGBufferHandle RasterData,
                  const FMaterialPassBindingLayout& Layout, FShaderFloat2 Extent)
{
    auto& Graph = Context.Builder;
    const auto& Results = Output.Visibility;
    const bool Compact = View.Visibility->bShadeBinning;
    const auto Args = Compact ? Results.ShadeArguments : Results.MaterialBins;
    const auto Bins = Compact ? Results.ShadePixels : Results.TileBins;
    const auto Load = Inputs.Load ? ERHILoadOp::Load : ERHILoadOp::Clear;
    auto Targets = Inputs.Targets;
    Targets.DepthStencil = {};
    for (auto& Color : Targets.Colors) if (Color.Texture.IsValid()) Color.Load = Load;
    Targets[1].Clear = {0, 0, 0, 0};

    constexpr std::array<std::uint32_t, 6> IndexData{0, 1, 2, 2, 1, 3};
    const auto Quad = Graph.CreateTransientBuffer({sizeof(IndexData), U::Index, ERHIMemoryUsage::CpuToGpu,
        "GPUDriven.ResolveQuad"}, std::as_bytes(std::span(IndexData)));
    return Graph.AddPass(Resolve.GetName(), Targets,
        [&](IRDGPassBuilder& Pass, const FRHIRenderTargetLayout& Target) -> FRDGExecuteFn
    {
        FMaterialPipelineTargetDesc Desc{.Targets = Target};
        Desc.bOverrideDepth = true;
        Desc.bOverrideCull = true;
        Desc.CullMode = ERHICullMode::None;
        const auto Pipeline = Inputs.Material.GetGraphicsPipeline(Inputs.Instance, Factory.GetName(),
            Resolve.GetName(), Desc, EMaterialPipelinePolicy::Exact);
        if (!Pipeline.IsValid()) return {};
        const FResolveParameters Base{Results.Ids, Bins, RasterData, View.ViewProjection,
            View.Sun, Extent, View.Lighting ? 1u : 0u, Compact ? 1u : 0u};
        const auto Prepare = [&](const auto& P) -> FRDGExecuteFn
        {
            const auto Params = Graph.PrepareInputs(Pass, P, Layout.GetParameterBindings(), {});
            const auto Geometry = Layout.PrepareGeometry(Graph, Pass, Factory, Pool);
            if (!Params || !Geometry || !Pass.ReadBuffer(Inputs.Globals, B::UniformRead)
                || !Pass.ReadBuffer(Inputs.Table) || !Pass.ReadBuffer(Quad, B::IndexInput)
                || !Pass.ReadBuffer(Args, B::IndirectRead)) return {};
            for (auto Texture : Inputs.Textures) if (!Pass.ReadTexture(Texture)) return {};
            return [Pipeline, Quad, Params, Geometry, Globals = Inputs.Globals, Table = Inputs.Table,
                    Ubo = Layout.MaterialGlobalsUboSlot, Rows = Layout.MaterialParamSsboSlot,
                    Args, Compact](const FRDGPassContext& Ctx)
            {
                auto& Cmd = Ctx.CommandList;
                Cmd.BindPipeline(Pipeline);
                Cmd.BindUniformBuffer(Ubo, Ctx.GetRHIBuffer(Globals, B::UniformRead));
                Cmd.BindStorageBuffer(Rows, Ctx.GetRHIBuffer(Table, B::ShaderRead));
                Cmd.BindIndexBuffer(Ctx.GetRHIBuffer(Quad, B::IndexInput));
                Params->Bind(Ctx);
                Geometry->Bind(Ctx);
                Cmd.DrawIndexedIndirect(Ctx.GetRHIBuffer(Args, B::IndirectRead),
                    Compact ? 0u : BinWords * sizeof(std::uint32_t), 1);
            };
        };
        if (Inputs.Motion.IsValid()) return Prepare(FVelocityResolveParameters{Base, Inputs.Motion});
        return Prepare(Base);
    });
}
} // namespace

const IMaterialVertexFactory& VisibilityFactory() noexcept { return Factory; }
const IMaterialPassTemplate& VisibilityTemplate() noexcept { return Resolve; }

struct FVisibilityPasses::FShaders
{
    TCompiledShader<FPrepare> Prepare;
    TCompiledShader<FRoute> Route;
    TCompiledShader<FClusterArguments> ClusterArguments;
    TCompiledShader<FClusterGather> ClusterGather;
    TCompiledShader<FHardware> Hardware;
    TCompiledShader<FClassify> Classify;
    TCompiledShader<FShadeReset> ShadeReset;
    TCompiledShader<FShadeCount> ShadeCount;
    TCompiledShader<FShadeReserve> ShadeReserve;
    TCompiledShader<FShadeScatter> ShadeScatter;
    TCompiledShader<FShadeValidate> ShadeValidate;
    TCompiledShader<FResetSoftware> ResetSoftware;
    TCompiledShader<FSoftware> Software;
    TCompiledShader<FEmitDepth> EmitDepth;
    FMaterialPassBindingLayout ResolveLayout, VelocityLayout;
    // Like the feature itself, pipeline preparation runs on the serial
    // declaration driver. Recorders retain frozen pipeline state only.
    mutable TGraphicsPipeline<FHardware> Raster;
    mutable TGraphicsPipeline<FEmitDepth> Depth;
};

bool FVisibilityPasses::Initialize(const FRenderContext& Context, std::string& Error)
{
    if (!Context.ShaderCompiler || !Context.Caps) return false;
    auto S = std::make_shared<FShaders>();
    const auto Compile = [&]<class Shader>(TCompiledShader<Shader>& Out)
    {
        Out = Context.ShaderCompiler->Compile<Shader>(Error);
        return static_cast<bool>(Out);
    };
    if (!Compile(S->Prepare) || !Compile(S->Route) || !Compile(S->Hardware) || !Compile(S->Classify)) return false;
    if (!Compile(S->ShadeReset) || !Compile(S->ShadeCount) || !Compile(S->ShadeReserve)
        || !Compile(S->ShadeScatter) || !Compile(S->ShadeValidate)) return false;
    if (Context.Caps->Raw.bShaderBufferInt64Atomics
        && (!Compile(S->ClusterArguments) || !Compile(S->ClusterGather)
            || !Compile(S->ResetSoftware) || !Compile(S->Software) || !Compile(S->EmitDepth))) return false;
    S->ResolveLayout = FMaterialPassBindingLayout::FromParameters<FResolveParameters>(Factory, true);
    S->VelocityLayout = FMaterialPassBindingLayout::FromParameters<FVelocityResolveParameters>(Factory, true);
    if (!S->VelocityLayout.IsValid(true))
    {
        Error = S->VelocityLayout.GetError();
        return false;
    }
    if (!S->ResolveLayout.IsValid(true))
    {
        Error = S->ResolveLayout.GetError();
        return false;
    }
    Shaders = std::move(S);
    return true;
}

bool FVisibilityPasses::Record(const FRenderFrameContext& Context, const FView& View,
                               FOutput& Output, const FVisibilityInputs& Inputs) const
{
    if (!Shaders || !View.Visibility || !View.Scene || !Context.Caps) return false;
    const auto& Options = *View.Visibility;
    const auto& Scene = *View.Scene;
    const auto& Device = Context.Caps->Raw;
    const auto& S = *Shaders;
    const bool Software = Options.SoftwareExtent > 0;
    const auto W = Context.TargetExtent.Width, H = Context.TargetExtent.Height;
    const auto Pixels = std::uint64_t{W} * H;
    const auto TileColumns = (W + 7ull) / 8, TileRows = (H + 7ull) / 8;
    const auto TileWords = TileColumns * TileRows + Pixels * 2;
    const auto RasterBytes = (Scene.Candidates.size() * (Software ? 6ull : 5ull) + 8ull) * 4;
    if (!W || !H || Scene.Candidates.empty() || RasterBytes > Device.MaxStorageBufferRange
        || RasterBytes / 4 > UINT32_MAX - 2048 || !Device.MaxIndirectDrawCount
        || Scene.Batches.size() > UINT32_MAX || Device.MaxColorAttachments < 2
        || Device.MaxComputeWorkGroupSize[1] < 8 || Device.MaxComputeWorkGroupCount[0] < PrepareThreads / 64
        || TileColumns > Device.MaxComputeWorkGroupCount[0] || TileRows > Device.MaxComputeWorkGroupCount[1]
        || Pixels > UINT32_MAX || TileWords > UINT32_MAX || TileWords * 4 > Device.MaxStorageBufferRange
        || (Software && (!S.Software || Options.SoftwareExtent > 64 || W > INT32_MAX / 256 || H > INT32_MAX / 256))
        || !(Options.NearDistance > 0) || !std::isfinite(Options.NearDistance) || !std::isfinite(Options.TimeSeconds)
        || !std::ranges::all_of(Options.Camera, [](float C) { return std::isfinite(C); })) return false;

    std::uint32_t Corners = Inputs.MaxRigidCorners;
    if (!Corners)
    {
        for (const auto& Batch : Scene.Batches)
            if (Batch.Geometry == EGeometry::Rigid)
                for (const auto& Candidate : std::span(Scene.Candidates).subspan(Batch.First, Batch.Count))
                    Corners = std::max(Corners, Candidate.IndexCount);
    }
    if (!Corners || Corners > UINT32_MAX - 2048 || std::uint64_t{Corners} * 4 > Device.MaxStorageBufferRange)
        return false;

    auto& Graph = Context.Builder;
    auto& Cache = Context.Pipelines;
    auto& V = Output.Visibility;
    V = {};
    V.Ids = Graph.CreateTransientTexture({W, H, 1, ERHIFormat::R32G32_UInt,
        T::ColorAttachment | T::Sampled | T::TransferSrc, "GPUDriven.Ids"});
    V.MaterialBins = Storage(Graph, "GPUDriven.MaterialBins", BinStorageWords * 4, U::Indirect | U::TransferSrc);
    V.TileBins = Storage(Graph, "GPUDriven.TileBins", TileWords * 4, U::TransferSrc);
    V.RasterCommands = Storage(Graph, "GPUDriven.RasterCommands",
        RasterBytes, U::Indirect | U::TransferSrc);
    const auto Identity = Storage(Graph, "GPUDriven.Identity", std::uint64_t{Corners} * 4, U::Index);
    const auto Data = PreparePrograms(Context, View, Inputs);
    if (!Data.IsValid()) return false;

    const auto Async = Context.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
    const auto Capacity = static_cast<std::uint32_t>(Scene.Candidates.size());
    if (!Graph.AddPass("GPUDriven.PrepareVisibility", Cache.GetOrCreateComputePipeline(S.Prepare),
        FPrepare::FParameters{Identity, V.MaterialBins, V.RasterCommands, Capacity, Corners},
        Dispatch2D({PrepareThreads, 1}), Async)) return false;
    const auto Extent = FShaderFloat2{static_cast<float>(W), static_cast<float>(H)};
    const FGPUSceneVertexParameters Pool{Inputs.Objects, Output.Visible, Inputs.Vertices, Inputs.Indices};
    struct FRange { std::uint32_t First, Count, Batch; };
    std::vector<FRange> Ranges;
    const auto RoutePipeline = Cache.GetOrCreateComputePipeline(S.Route);
    for (std::uint32_t I = 0; I < Scene.Batches.size(); ++I)
    {
        const auto& Batch = Scene.Batches[I];
        if (Batch.Geometry != EGeometry::Rigid) continue;
        if (!Graph.AddPass("GPUDriven.RasterBin", RoutePipeline, FRoute::FParameters{Pool, Data,
            Output.Commands, Output.Counts, V.RasterCommands, View.ViewProjection, Extent, Options.SoftwareExtent,
            Batch.First, Batch.Count, I, Capacity}, Dispatch2D({Batch.Count, 1}), Async)) return false;
        Ranges.push_back({Batch.First, Batch.Count, I});
    }
    if (Ranges.empty()) return false;

    FRDGBufferHandle Commands = V.RasterCommands;
    FRDGBufferHandle Counts = Output.Counts;
    if (Software)
    {
        const auto Limit = Device.MaxIndirectDrawCount;
        const auto Windows = 1u + (Capacity - 1u) / Limit;
        V.ClusterArguments = Storage(Graph, "GPUDriven.ClusterArguments", (8ull + Windows) * 4,
            U::Indirect | U::TransferSrc);
        if (!Graph.AddPass("GPUDriven.ClusterBatchArgs", Cache.GetOrCreateComputePipeline(S.ClusterArguments),
            FClusterArguments::FParameters{V.RasterCommands, V.ClusterArguments, Capacity, Limit},
            Dispatch2D({1, 1}), Async)) return false;
        Commands = Storage(Graph, "GPUDriven.HardwareDraws",
            std::uint64_t{Capacity} * sizeof(FRHIDrawIndexedIndirectCommand), U::Indirect);
        Counts = V.ClusterArguments;
        if (!Graph.AddPass("GPUDriven.ClusterBatchGather", Cache.GetOrCreateComputePipeline(S.ClusterGather),
            FClusterGather::FParameters{V.RasterCommands, Commands, Capacity, Counts},
            [](FComputePassContext& Cmd, const FClusterGather::FParameters& P)
            {
                Cmd.DispatchIndirect(P.Arguments, 16);
            }, Async)) return false;
        Ranges.clear();
        for (std::uint32_t I = 0; I < Windows; ++I)
            Ranges.push_back({I * Limit, std::min(Limit, Capacity - I * Limit), I + 8});
    }

    FRHIGraphicsPipelineState State{};
    State.CullMode = ERHICullMode::None;
    State.bDepthTest = State.bDepthWrite = true;
    State.DepthCompareOp = ERHICompareOp::Greater;
    if (!S.Raster.IsValid())
    {
        State.DebugName = "GPUDriven.VisBuffer";
        S.Raster = Cache.PrepareGraphicsPipeline(S.Hardware, State);
    }

    FRDGRenderTargetBindingSlots Targets{};
    Targets[0] = {V.Ids, ERHILoadOp::Clear, ERHIStoreOp::Store, {0, 0, 0, 0}};
    Targets.DepthStencil = {Inputs.Targets.DepthStencil.Texture, Inputs.Load ? ERHILoadOp::Load : ERHILoadOp::Clear, ERHIStoreOp::Store, 0.f};
    if (!Graph.AddPass("GPUDriven.VisBuffer", S.Raster, FHardware::FParameters{Pool, Data, View.ViewProjection,
        Identity, Commands, Counts, Targets},
        [Ranges](FGraphicsPassContext& Cmd, const FHardware::FParameters& P)
        {
            for (const auto& Range : Ranges)
                Cmd.DrawIndexedIndirectCount(P.Commands, std::uint64_t{Range.First} * sizeof(FRHIDrawIndexedIndirectCommand),
                    P.Counts, std::uint64_t{Range.Batch} * 4, Range.Count);
        })) return false;

    if (Software)
    {
        V.SoftwareDepth = Storage(Graph, "GPUDriven.SoftwareDepth", Pixels * 8, U::TransferSrc);
        if (!Graph.AddPass("GPUDriven.ClearSoftware", Cache.GetOrCreateComputePipeline(S.ResetSoftware),
            FResetSoftware::FParameters{V.SoftwareDepth, W, H}, Dispatch2D({W, H}), Async)) return false;
        const auto Sw = Cache.GetOrCreateComputePipeline(S.Software);
        if (!Graph.AddPass("GPUDriven.SwRaster", Sw, FSoftware::FParameters{Pool, Data, V.RasterCommands,
            V.SoftwareDepth, View.ViewProjection, Extent, Capacity, V.ClusterArguments},
            [](FComputePassContext& Cmd, const FSoftware::FParameters& P)
            {
                Cmd.DispatchIndirect(P.Arguments);
            }, Async)) return false;
        if (!S.Depth.IsValid())
        {
            State.DebugName = "GPUDriven.EmitDepthTargets";
            S.Depth = Cache.PrepareGraphicsPipeline(S.EmitDepth, State);
        }
        Targets[0].Load = ERHILoadOp::Load;
        Targets.DepthStencil.Load = ERHILoadOp::Load;
        if (!Graph.AddPass("GPUDriven.EmitDepthTargets", S.Depth,
            FEmitDepth::FParameters{V.SoftwareDepth, W, Targets}, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); }))
            return false;
    }

    const auto& Eye = Options.Camera;
    if (!Graph.AddPass("GPUDriven.MaterialClassify", Cache.GetOrCreateComputePipeline(S.Classify),
        FClassify::FParameters{V.Ids, Output.Visible, Inputs.Objects, V.RasterCommands, V.MaterialBins, V.TileBins,
            {Eye[0], Eye[1], Eye[2], Options.NearDistance}}, Dispatch2D({W, H}), Async)) return false;
    if (Options.bShadeBinning)
    {
        if (Inputs.MaterialRows.empty() || Inputs.MaterialRows.size() != Scene.Materials.size()) return false;
        const auto Rows = 1ull + *std::ranges::max_element(Inputs.MaterialRows);
        const auto BinSize = 12 + 8 * Rows;
        const auto MaxX = Device.MaxComputeWorkGroupCount[0];
        const auto MaxGroups = std::uint64_t{MaxX} * Device.MaxComputeWorkGroupCount[1];
        if ((Pixels+63)/64 > MaxGroups || std::min<std::uint64_t>(Rows,Pixels) > MaxGroups) return false;
        if (BinSize > UINT32_MAX || BinSize * 4 > Device.MaxStorageBufferRange
            || (Rows + 63) / 64 > Device.MaxComputeWorkGroupCount[0]) return false;
        const auto Count = V.ShadeCapacity = static_cast<std::uint32_t>(Rows);
        V.ShadeBins = Storage(Graph, "GPUDriven.ShadeBins", BinSize * 4, U::Indirect | U::TransferSrc);
        V.ShadePixels = Storage(Graph, "GPUDriven.ShadePixels", Pixels * 4, U::TransferSrc);
        V.ShadeArguments = Storage(Graph, "GPUDriven.ShadeArguments", (5 + Rows * 4) * 4,
            U::Indirect | U::TransferSrc);
        if (!Graph.AddPass("GPUDriven.ShadeReset", Cache.GetOrCreateComputePipeline(S.ShadeReset),
            FShadeReset::FParameters{V.ShadeBins, Count}, Dispatch2D({std::max(Count, 12u), 1}), Async)
            || !Graph.AddPass("GPUDriven.ShadeCount", Cache.GetOrCreateComputePipeline(S.ShadeCount),
                FShadeCount::FParameters{V.Ids, Output.Visible, V.ShadeBins, Count},
                Dispatch2D({(W + 1) / 2, (H + 1) / 2}), Async)
            || !Graph.AddPass("GPUDriven.ShadeReserve", Cache.GetOrCreateComputePipeline(S.ShadeReserve),
                FShadeReserve::FParameters{V.ShadeBins, V.ShadeArguments, Count, MaxX}, Dispatch2D({64, 1}), Async)
            || !Graph.AddPass("GPUDriven.ShadeScatter", Cache.GetOrCreateComputePipeline(S.ShadeScatter),
                FShadeScatter::FParameters{V.Ids, Output.Visible, V.ShadeBins, V.ShadePixels, Count},
                Dispatch2D({W, H}), Async)
            || !Graph.AddPass("GPUDriven.ShadeValidate", Cache.GetOrCreateComputePipeline(S.ShadeValidate),
                FShadeValidate::FParameters{V.ShadeBins, V.ShadeArguments, V.MaterialBins, Count, MaxX},
                Dispatch2D({64, 1}), Async)) return false;
    }
    return ResolveTiles(Context, View, Inputs, Output, Pool, Data,
        Inputs.Motion.IsValid() ? S.VelocityLayout : S.ResolveLayout, Extent);
}
} // namespace Maho::GPUDriven
