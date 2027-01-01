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

bool ResolveTiles(const FRenderFrameContext& Context, const FView& View, const FVisibilityInputs& Inputs,
                  const FOutput& Output, const FGPUSceneVertexParameters& Pool,
                  FShaderFloat2 Extent)
{
    auto& Graph = Context.Builder;
    const auto& Results = Output.Visibility;
    const bool Compact = Results.ShadeArguments.IsValid();
    const auto Args = Compact ? Results.ShadeArguments : Results.MaterialBins;
    const auto Load = Inputs.Load ? ERHILoadOp::Load : ERHILoadOp::Clear;
    auto Targets = Inputs.Targets;
    Targets.DepthStencil = {};
    for (auto& Color : Targets.Colors) if (Color.Texture.IsValid()) Color.Load = Load;
    Targets[1].Clear = {0, 0, 0, 0};

    if (Inputs.ActiveResolvePrograms.empty())
        return Graph.AddPass("GPUDriven.ClearResolve", Targets,
            [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
            {
                return [](const FRDGPassContext&) {};
            });
    constexpr std::array<std::uint32_t, 6> IndexData{0, 1, 2, 2, 1, 3};
    const auto Index = Compact ? Results.ShadePixels :
        Graph.CreateTransientBuffer({sizeof(IndexData), U::Index, ERHIMemoryUsage::CpuToGpu,
        "GPUDriven.ResolveQuad"}, std::as_bytes(std::span(IndexData)));
    return Graph.AddPass(Resolve.GetName(), Targets,
        [&](IRDGPassBuilder& Pass, const FRHIRenderTargetLayout& Target) -> FRDGExecuteFn
    {
        FMaterialPipelineTargetDesc Desc{.Targets = Target};
        Desc.bOverrideDepth = true;
        Desc.bOverrideCull = true;
        Desc.CullMode = ERHICullMode::None;
        if (Compact) Desc.Topology = ERHIPrimitiveTopology::PointList;
        const FResolveParameters Base{Results.Ids, Results.TileBins, View.ViewProjection,
            View.Sun, Extent, View.Lighting ? 1u : 0u, Compact ? 1u : 0u, {View.MaterialTime,Inputs.Motion.IsValid() ? Inputs.PreviousMaterialTime : View.MaterialTime},View.MaterialEye()};
        if (!Pass.ReadBuffer(Inputs.Globals, B::UniformRead) || !Pass.ReadBuffer(Inputs.Table)
            || !Pass.ReadBuffer(Index, B::IndexInput) || !Pass.ReadBuffer(Args, B::IndirectRead)) return {};
        for (auto Texture : Inputs.Textures) if (!Pass.ReadTexture(Texture)) return {};
        const auto Prepare = [&]<class P>(const P& Values) -> FRDGExecuteFn
        {
            struct FDraw
            {
                FRHIPipelineHandle Pipeline;
                std::uint32_t Ubo, Rows;
                std::uint64_t CommandOffset;
                TRDGPassInputs<P> Params;
                TRDGPassInputs<FGPUSceneVertexParameters> Geometry;
                FPreparedMaterialResources Extra;
            };
            std::vector<FDraw> Draws;
            Draws.reserve(Inputs.ActiveResolvePrograms.size());
            for (const auto Id : Inputs.ActiveResolvePrograms)
            {
                const auto& [Instance,Layout] = Inputs.ResolvePrograms[Id];
                if (!Layout.IsValid(true)) return {};
                const auto Pipeline = Inputs.Material.GetGraphicsPipeline(Instance, Factory.GetName(),
                    Resolve.GetName(), Desc, EMaterialPipelinePolicy::Exact);
                if (!Pipeline.IsValid()) return {};
                auto Params = Graph.PrepareInputs(Pass, Values, Layout.GetParameterBindings(), {});
                auto Geometry = Layout.PrepareGeometry(Graph, Pass, Factory, Pool);
                auto Extra = PrepareMaterialResources(Graph, Pass, Layout, View.Resources, Inputs.Targets);
                if (!Params || !Geometry || !Extra) return {};
                const auto Offset = Compact ? std::uint64_t{Id} * sizeof(FRHIDrawIndexedIndirectCommand)
                                            : BinWords * sizeof(std::uint32_t);
                Draws.push_back({Pipeline, Layout.MaterialGlobalsUboSlot, Layout.MaterialParamSsboSlot, Offset,
                    std::move(*Params), std::move(*Geometry), std::move(*Extra)});
            }
            return [Draws=std::move(Draws), Index, Globals=Inputs.Globals, Table=Inputs.Table, Args]
                    (const FRDGPassContext& Ctx)
            {
                auto& Cmd = Ctx.CommandList;
                const auto Commands = Ctx.GetRHIBuffer(Args, B::IndirectRead);
                const auto Uniform = Ctx.GetRHIBuffer(Globals, B::UniformRead);
                const auto Rows = Ctx.GetRHIBuffer(Table, B::ShaderRead);
                const auto Indices = Ctx.GetRHIBuffer(Index, B::IndexInput);
                for (const auto& D : Draws)
                {
                    Cmd.BindPipeline(D.Pipeline);
                    Cmd.BindUniformBuffer(D.Ubo, Uniform);
                    Cmd.BindStorageBuffer(D.Rows, Rows);
                    Cmd.BindIndexBuffer(Indices);
                    D.Params.Bind(Ctx);
                    D.Geometry.Bind(Ctx);
                    D.Extra.Bind(Ctx);
                    Cmd.DrawIndexedIndirect(Commands, D.CommandOffset, 1);
                }
            };
        };
        if (Inputs.Motion.IsValid()) return Prepare(FVelocityResolveParameters{Base, Inputs.Motion});
        return Prepare(Base);
    });
}
} // namespace

const IMaterialVertexFactory& VisibilityFactory() noexcept { return Factory; }
const IMaterialPassTemplate& VisibilityTemplate() noexcept { return Resolve; }

struct FVisibilityMaterials
{
    std::uint32_t MaterialCount{}, SlotCount{}, ProgramCount{}, OrderedCount{}, OrderOffset{};
    std::uint32_t SingleDisplacementSlot = UINT32_MAX;
    std::vector<std::uint32_t> Remap;
    bool HasDisplacementImages{};
    std::vector<bool> NeedsImages;
    TCompiledShader<FRoute> Route;
    TCompiledShader<FHardware> Hardware;
    TCompiledShader<FSoftware> Software;
    mutable TGraphicsPipeline<FHardware> Raster;
};

FVisibilityRowLayout VisibilityRowLayout(const FVisibilityMaterials& Materials) noexcept
{
    return {Materials.MaterialCount, Materials.SlotCount, Materials.Remap};
}

std::shared_ptr<const FVisibilityMaterials> CompileVisibilityMaterials(
    const FRenderContext& Context, const FMaterialSilhouettes& Table,
    std::span<const FVisibilityMaterialRow> Rows, std::string& Error)
{
    const auto Invalid = [&](const char* Reason) -> std::shared_ptr<const FVisibilityMaterials>
    {
        Error = Reason;
        return {};
    };
    if (!Context.ShaderCompiler || !Context.Material || !Context.Caps || !Table.IsValid() || Rows.empty())
        return Invalid("Invalid visibility material inputs");
    const auto Capacity = Context.Material->GetStats().InstanceCapacity;
    const auto MaxWords = std::min<std::uint64_t>(UINT32_MAX,
        Context.Caps->Raw.MaxStorageBufferRange / sizeof(std::uint32_t));
    if (Rows.size() > MaxWords) return Invalid("Visibility selection table too large");
    auto S = std::make_shared<FVisibilityMaterials>();
    S->MaterialCount = static_cast<std::uint32_t>(Rows.size());
    for (const auto& [Slot, Program, Textures, Values, ResolveProgram] : Rows)
    {
        if (Slot >= (1u << 30) || Slot >= Capacity || Program > Table.Programs.size()
            || (ResolveProgram != UINT32_MAX && ResolveProgram >= Rows.size())
            || (Program && (ResolveProgram == UINT32_MAX || !Table.Programs[Program-1].Coverage.empty())))
            return Invalid("Invalid visibility slot or opaque silhouette");
        if (ResolveProgram != UINT32_MAX)
            S->ProgramCount = std::max(S->ProgramCount, ResolveProgram + 1);
        const auto Used = Program ? Table.Programs[Program-1].Inputs() : FMaterialInputUsage{};
        S->HasDisplacementImages |= Used.Textures != 0;
        S->NeedsImages.push_back(Used.Textures != 0);
        if (Textures.size() != Used.Textures || Values.size() != Used.Values
            || std::ranges::any_of(Textures, [&](auto Id){
                return !Context.Caps->bBindlessActive || Id >= Context.Caps->Raw.MaxBindlessTextures
                    || Id > FMaterialTextureRef::KSlotMask;
            })
            || std::ranges::any_of(Values, [](const auto& Value){
                return !std::ranges::all_of(Value, [](float X){ return std::isfinite(X); });
            })) return Invalid("Invalid displacement resources");
        S->SlotCount = std::max(S->SlotCount, Slot + 1);
    }
    if (!Table.Programs.empty())
    {
        const auto Use = Table.Inputs();
        const auto Stride = 1ull + Use.Textures + 4ull * Use.Values;
        if (S->SlotCount * Stride > MaxWords - S->MaterialCount)
            return Invalid("Visibility silhouette mapping too large");
        S->Remap.resize(S->SlotCount * Stride, 0u);
        std::vector<bool> Set(S->SlotCount);
        std::uint32_t DisplacedSlots = 0;
        for (const auto& Row : Rows)
        {
            const auto& [Slot, Program, Textures, Values, ResolveProgram] = Row;
            auto* Out = S->Remap.data() + Slot * Stride;
            if (Set[Slot] && (Out[0] != Program || Stride != 1))
                return Invalid("Conflicting silhouettes for one visibility slot");
            // Material rows can alias one physical slot. Count each unique
            // displaced slot once, after checking its resource mapping.
            if (Program && !Set[Slot])
                S->SingleDisplacementSlot = ++DisplacedSlots == 1 ? Slot : UINT32_MAX;
            Set[Slot] = true;
            *Out++ = Program;
            std::ranges::copy(Textures,Out);
            Out += Use.Textures;
            for (const auto& Value : Values)
                for (float X : Value) *Out++ = std::bit_cast<std::uint32_t>(X);
        }
    }
    // Once per attachment, put all slots for one PSO next to each other.
    // Never reorder the material table: coverage, motion and instance values
    // use the original physical slot. Holes do not enter the prefix scan.
    std::vector<std::pair<std::uint32_t,std::uint32_t>> Ordered;
    Ordered.reserve(Rows.size());
    for (const auto& Row : Rows) Ordered.emplace_back(Row.Slot, Row.ResolveProgram);
    std::ranges::sort(Ordered);
    Ordered.erase(std::unique(Ordered.begin(), Ordered.end()), Ordered.end());
    for (std::size_t I=1; I<Ordered.size(); ++I)
        if (Ordered[I-1].first == Ordered[I].first) return Invalid("Conflicting programs for one visibility slot");
    std::erase_if(Ordered, [](auto Pair) { return Pair.second == UINT32_MAX; });
    S->OrderedCount = static_cast<std::uint32_t>(Ordered.size());
    if (S->ProgramCount > 1)
    {
        if (Ordered.size() + S->ProgramCount + 1ull > MaxWords - S->MaterialCount - S->Remap.size())
            return Invalid("Visibility resolve mapping too large");
        std::ranges::sort(Ordered, [](auto A, auto B) {
            return A.second == B.second ? A.first < B.first : A.second < B.second;
        });
        S->OrderOffset = S->MaterialCount + static_cast<std::uint32_t>(S->Remap.size());
        for (const auto& Pair : Ordered) S->Remap.push_back(Pair.first);
        std::uint32_t Rank = 0;
        for (std::uint32_t Id=0; Id<S->ProgramCount; ++Id)
        {
            if (Rank == Ordered.size() || Ordered[Rank].second != Id)
                return Invalid("Missing visibility resolve program");
            S->Remap.push_back(Rank);
            do { ++Rank; } while (Rank < Ordered.size() && Ordered[Rank].second == Id);
        }
        S->Remap.push_back(Rank);
    }
    else S->OrderedCount = S->SlotCount;
    const auto& Compiler = *Context.ShaderCompiler;
    S->Route = Compiler.CompileCompute<FRoute>(Table,Error);
    if (!S->Route) return {};
    S->Hardware = Compiler.CompileGraphics<FHardware>(Table,Error);
    if (!S->Hardware) return {};
    if (Context.Caps->Raw.bShaderBufferInt64Atomics)
    {
        S->Software = Compiler.CompileCompute<FSoftware>(Table,Error);
        if (!S->Software) return {};
    }
    return S;
}

struct FVisibilityPasses::FShaders
{
    TCompiledShader<FPrepare> Prepare;
    TCompiledShader<FClusterArguments> ClusterArguments;
    TCompiledShader<FClusterGather> ClusterGather;
    TCompiledShader<FClassify> Classify;
    TCompiledShader<FShadeReset> ShadeReset;
    TCompiledShader<FShadeCount> ShadeCount;
    TCompiledShader<FShadeReserve> ShadeReserve;
    TCompiledShader<FShadeScatter> ShadeScatter;
    TCompiledShader<FShadeValidate> ShadeValidate;
    TCompiledShader<FResetSoftware> ResetSoftware;
    TCompiledShader<FEmitDepth> EmitDepth;
    // Like the feature itself, pipeline preparation runs on the serial
    // declaration driver. Recorders retain frozen pipeline state only.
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
    if (!Compile(S->Prepare) || !Compile(S->Classify)) return false;
    if (!Compile(S->ShadeReset) || !Compile(S->ShadeCount) || !Compile(S->ShadeReserve)
        || !Compile(S->ShadeScatter) || !Compile(S->ShadeValidate)) return false;
    if (Context.Caps->Raw.bShaderBufferInt64Atomics
        && (!Compile(S->ClusterArguments) || !Compile(S->ClusterGather)
            || !Compile(S->ResetSoftware) || !Compile(S->EmitDepth))) return false;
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
    if (!Inputs.Programs || !Inputs.SelectionRows.IsValid()) return false;
    const auto& S = *Shaders;
    const auto& M = *Inputs.Programs;
    if (Inputs.ResolvePrograms.size() != M.ProgramCount) return false;
    const auto Active = Inputs.ActiveResolvePrograms;
    for (std::size_t I=0; I<Active.size(); ++I)
        if (Active[I]>=M.ProgramCount || (I && Active[I]<=Active[I-1])) return false;
    const auto Layout = VisibilityRowLayout(M);
    if (!Layout.Fits(Scene.Materials.size(), Context.Builder.GetBufferSize(Inputs.SelectionRows),
                     Context.Parameters.Constants.MaxInstances)) return false;
    const auto Offset = Layout.MaterialCount;
    std::vector<FRDGTextureHandle> Displacement;
    for (auto Index : Inputs.DisplacementImageIndices)
    {
        if (Index >= Inputs.Textures.size() || !Inputs.Textures[Index].IsValid()) return false;
        Displacement.push_back(Inputs.Textures[Index]);
    }
    // Empty dependencies are legitimate if no textured WPO row is drawn.
    if (Displacement.empty() && M.HasDisplacementImages)
        for (const auto& Candidate : Scene.Candidates)
            if (Candidate.Draw.MaterialIndex >= M.NeedsImages.size()
                || (Candidate.Intent.Allows(Gameplay::ERenderParticipation::VertexDisplacement)
                    && M.NeedsImages[Candidate.Draw.MaterialIndex])) return false;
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
        || (Software && (!M.Software || Options.SoftwareExtent > 64 || W > INT32_MAX / 256 || H > INT32_MAX / 256))
        || !(Options.NearDistance > 0) || !std::isfinite(Options.NearDistance)
        || !std::ranges::all_of(Options.Camera, [](float C) { return std::isfinite(C); })) return false;

    std::uint32_t Corners = Inputs.MaxRigidCorners;
    if (!Corners)
    {
        for (const auto& Batch : Scene.Batches)
            if (Batch.Geometry == EGeometry::Rigid)
                for (std::size_t I = Batch.First; I < std::size_t(Batch.First) + Batch.Count; ++I)
                    Corners = std::max(Corners, Scene.Candidates[I].IndexCount);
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
    const auto Data = Inputs.SelectionRows;

    const auto Async = Context.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
    const auto Capacity = static_cast<std::uint32_t>(Scene.Candidates.size());
    if (!Graph.AddPass("GPUDriven.PrepareVisibility", Cache.GetOrCreateComputePipeline(S.Prepare),
        FPrepare::FParameters{Identity, V.MaterialBins, V.RasterCommands, Capacity, Corners},
        Dispatch2D({PrepareThreads, 1}), Async)) return false;
    const auto Extent = FShaderFloat2{static_cast<float>(W), static_cast<float>(H)};
    const FGPUSceneVertexParameters Pool{Inputs.Objects, Output.Visible, Inputs.Vertices, Inputs.Indices};
    struct FRange { std::uint32_t First, Count, Batch; };
    std::vector<FRange> Ranges;
    const auto RoutePipeline = Cache.GetOrCreateComputePipeline(M.Route);
    for (std::uint32_t I = 0; I < Scene.Batches.size(); ++I)
    {
        const auto& Batch = Scene.Batches[I];
        if (Batch.Geometry != EGeometry::Rigid) continue;
        if (!Graph.AddPass("GPUDriven.RasterBin", RoutePipeline, FRoute::FParameters{Pool, Data,
            Output.Commands, Output.Counts, V.RasterCommands, View.ViewProjection, Extent, Options.SoftwareExtent,
            Batch.First, Batch.Count, I, Capacity, View.MaterialTime, Offset, Displacement}, Dispatch2D({Batch.Count, 1}), Async)) return false;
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
    if (!M.Raster.IsValid())
    {
        State.DebugName = "GPUDriven.VisBuffer";
        M.Raster = Cache.PrepareGraphicsPipeline(M.Hardware, State);
    }

    FRDGRenderTargetBindingSlots Targets{};
    Targets[0] = {V.Ids, ERHILoadOp::Clear, ERHIStoreOp::Store, {0, 0, 0, 0}};
    Targets.DepthStencil = {Inputs.Targets.DepthStencil.Texture, Inputs.Load ? ERHILoadOp::Load : ERHILoadOp::Clear, ERHIStoreOp::Store, 0.f};
    if (!Graph.AddPass("GPUDriven.VisBuffer", M.Raster, FHardware::FParameters{Pool, Data, View.ViewProjection,
        Identity, Commands, Counts, Targets, View.MaterialTime, Offset, M.SingleDisplacementSlot, Displacement},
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
        const auto Sw = Cache.GetOrCreateComputePipeline(M.Software);
        if (!Graph.AddPass("GPUDriven.SwRaster", Sw, FSoftware::FParameters{Pool, Data, V.RasterCommands,
            V.SoftwareDepth, View.ViewProjection, Extent, Capacity, V.ClusterArguments, View.MaterialTime, Offset, Displacement},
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
    V.ResolveProgramCount = Active.empty() ? 0u : M.ProgramCount;
    if (V.ResolveProgramCount > 1 || (V.ResolveProgramCount == 1 && Options.bShadeBinning))
    {
        const std::uint64_t Rows = Layout.SlotCount;
        const auto BinSize = 12 + 8 * Rows;
        const auto ArgSize = 5ull * M.ProgramCount + 4 * Rows;
        const auto MaxX = Device.MaxComputeWorkGroupCount[0];
        const auto MaxGroups = std::uint64_t{MaxX} * Device.MaxComputeWorkGroupCount[1];
        if ((Pixels+63)/64 > MaxGroups || std::min<std::uint64_t>(Rows,Pixels) > MaxGroups) return false;
        if (BinSize > UINT32_MAX || BinSize * 4 > Device.MaxStorageBufferRange
            || ArgSize > UINT32_MAX || ArgSize * 4 > Device.MaxStorageBufferRange
            || (Rows + 63) / 64 > Device.MaxComputeWorkGroupCount[0]) return false;
        const auto Count = V.ShadeCapacity = static_cast<std::uint32_t>(Rows);
        V.ShadeBins = Storage(Graph, "GPUDriven.ShadeBins", BinSize * 4, U::Indirect | U::TransferSrc);
        V.ShadePixels = Storage(Graph, "GPUDriven.ShadePixels", Pixels * 4, U::TransferSrc | U::Index);
        V.ShadeArguments = Storage(Graph, "GPUDriven.ShadeArguments", ArgSize * 4,
            U::Indirect | U::TransferSrc);
        if (!Graph.AddPass("GPUDriven.ShadeReset", Cache.GetOrCreateComputePipeline(S.ShadeReset),
            FShadeReset::FParameters{V.ShadeBins, V.ShadeArguments, Count, M.ProgramCount},
            Dispatch2D({std::max(Count, 12u), 1}), Async)
            || !Graph.AddPass("GPUDriven.ShadeCount", Cache.GetOrCreateComputePipeline(S.ShadeCount),
                FShadeCount::FParameters{V.Ids, Output.Visible, V.ShadeBins, Count},
                Dispatch2D({(W + 1) / 2, (H + 1) / 2}), Async)
            || !Graph.AddPass("GPUDriven.ShadeReserve", Cache.GetOrCreateComputePipeline(S.ShadeReserve),
                FShadeReserve::FParameters{V.ShadeBins, V.ShadeArguments, Inputs.SelectionRows,
                    M.OrderedCount, MaxX, M.OrderOffset, M.ProgramCount}, Dispatch2D({64, 1}), Async)
            || !Graph.AddPass("GPUDriven.ShadeScatter", Cache.GetOrCreateComputePipeline(S.ShadeScatter),
                FShadeScatter::FParameters{V.Ids, Output.Visible, V.ShadeBins, V.ShadePixels, Count},
                Dispatch2D({(W + 1) / 2, (H + 1) / 2}), Async)
            || !Graph.AddPass("GPUDriven.ShadeValidate", Cache.GetOrCreateComputePipeline(S.ShadeValidate),
                FShadeValidate::FParameters{V.ShadeBins, V.ShadeArguments, V.MaterialBins, Inputs.SelectionRows,
                    M.OrderedCount, MaxX, M.OrderOffset, M.ProgramCount},
                Dispatch2D({64, 1}), Async)) return false;
    }
    return ResolveTiles(Context, View, Inputs, Output, Pool, Extent);
}
} // namespace Maho::GPUDriven
