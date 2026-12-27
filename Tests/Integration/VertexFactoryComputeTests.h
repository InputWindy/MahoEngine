// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/MaterialTemplates.h>
#include <Material/VertexFactories.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

namespace Maho::Tests
{
namespace VertexComputeTest
{
MAHO_BEGIN_SHADER_PARAMETERS(FProbe)
    MAHO_WRITE_BUFFER(Results)
    MAHO_SHADER_VALUE(std::uint32_t, First)
MAHO_END_SHADER_PARAMETERS()

// One triangle per factory. Entry zero of each visible list is deliberately skipped.
template<class VF>
bool AddProbe(IRDGService& RDG, FRDGBuilder& Graph, const IShaderCompiler& Compiler, FRDGBufferHandle Out,
              const VF& Factory, typename VF::FParameters Params, std::uint32_t First)
{
    const auto Layout = FMaterialPassBindingLayout::FromParameters<FProbe>(Factory, false, {.Texture2D = 0});
    if (!Layout.IsValid(false) || Layout.GetParameterBindings().size() != 2) return false;
    std::string Code;
    Factory.EmitGlsl(EShaderStageType::Compute, FMaterialEmitContext{}, Code);
    std::string Source = "#version 460\n";
    Source += Layout.GetDeclarations();
    Source += Code;
    Source += R"glsl(
layout(local_size_x=1) in;
void main() {
    uint corner = gl_GlobalInvocationID.x;
    FVertexFactoryOutput v = GetVertexFactoryOutput(corner, 1u);
    uint i = (Params.First + corner) * 16u;
    for (uint k = 0u; k < 3u; ++k) {
        Results[i + k] = floatBitsToUint(v.WorldPosition[k]);
        Results[i + 3u + k] = floatBitsToUint(v.PreviousWorldPosition[k]);
        Results[i + 6u + k] = floatBitsToUint(v.WorldNormal[k]);
    }
    for (uint k = 0u; k < 4u; ++k) Results[i + 9u + k] = floatBitsToUint(v.WorldTangent[k]);
    Results[i + 13u] = floatBitsToUint(v.UV0.x);
    Results[i + 14u] = floatBitsToUint(v.UV0.y);
    Results[i + 15u] = v.MaterialIndex;
}
)glsl";
    std::vector<std::uint32_t> Words;
    std::string Error;
    if (!Compiler.CompileGlslStageToSpirvWithDiagnostics(Source, EShaderStageType::Compute, VF::Name, Words, Error))
    {
        std::fprintf(stderr, "VF compute probe failed: %s\n", Error.c_str());
        return false;
    }
    const FRHIComputePipelineDesc Desc{FRHIShaderBytecode::FromSpirV(Words), Layout.Layout, VF::Name};
    const auto PSO = RDG.GetOrCreateComputePipeline(Desc);
    if (!PSO.IsValid()) return false;
    const auto Slot = Layout.GetParameterBindings()[0].Slot;
    const auto Offset = Layout.GetParameterBindings()[1].Offset;
    return Graph.AddPass(VF::Name, [&](IRDGPassBuilder& Pass) -> FRDGExecuteFn
    {
        const auto Geometry = Layout.PrepareGeometry(Graph.View(), Pass, Factory, Params);
        if (!Geometry || !Pass.WriteBuffer(Out)) return {};
        return [=](const FRDGPassContext& Ctx)
        {
            auto& Cmd = Ctx.CommandList;
            Cmd.BindComputePipeline(PSO);
            Geometry->Bind(Ctx);
            Cmd.BindStorageBuffer(Slot, Ctx.GetRHIBuffer(Out, ERHIBufferState::StorageReadWrite));
            Cmd.PushConstants(Offset, std::as_bytes(std::span(&First, 1)));
            Cmd.Dispatch(3);
        };
    }, ERDGPassFlags::NeverCull);
}
} // namespace VertexComputeTest

// The caller already advanced the shared task system for this tick.
inline bool CheckVertexCompute(IRDGService& RDG, IRHI& RHI, const IShaderCompiler& Compiler, FTaskSystem& Tasks)
{
    std::array<std::uint32_t, 9 * 16> Actual{};
    const FRHIBufferDesc Desc{sizeof(Actual), ERHIBufferUsage::Storage, ERHIMemoryUsage::GpuToCpu, "VF.Results"};
    struct FOutput
    {
        IRHI& Device;
        FRHIBufferHandle Handle;
        bool Retired = true;
        ~FOutput() { if (Retired && Handle.IsValid()) Device.DestroyBuffer(Handle); }
    } Output{RHI, RHI.CreateBuffer(Desc)};
    if (!Output.Handle.IsValid()) return false;
    FRDGBuilder Graph(RDG);
    const auto Out = Graph.ImportExternalBuffer("VF.Results", Output.Handle, Desc, ERHIBufferState::Undefined);
    if (!Out.IsValid()) return false;
    const auto Upload = [&](const auto& Data)
    {
        const auto Bytes = std::as_bytes(std::span(Data));
        return Graph.CreateTransientBuffer({Bytes.size(), ERHIBufferUsage::Storage,
            ERHIMemoryUsage::CpuToGpu, "VF.Source"}, Bytes);
    };

    std::array<FVertexObjectData, 2> Objects{};
    Objects[1].World = {-2,0,0,0, 0,2,0,0, 0,0,2,0, 2,8,16,1};
    Objects[1].PreviousWorld[12] = -8;
    Objects[1].MaterialIndex = 77; // The section material must override this value.
    std::array<FPulledVertex, 4> Vertices{};
    std::array<FDeformedVertex, 4> Deformed{};
    for (std::size_t I = 1; I < Vertices.size(); ++I)
    {
        const auto X = static_cast<float>(I);
        Vertices[I].Position = {X, 2*X, 4*X};
        Vertices[I].UV0 = {X/4, 0.5f};
        Deformed[I].Current = Vertices[I];
        Deformed[I].PreviousPosition = {X+4, 2*X, 4*X+1};
    }
    const auto Object = Upload(Objects);
    const auto Vertex = Upload(Vertices);
    const auto Draw = Upload(std::array<FPulledDraw, 2>{{{}, {1, 1, 1, 31}}});
    const auto Index = Upload(std::array<std::uint32_t, 4>{0, 2, 0, 1});
    // Read bytes 3, 4, 5 across a word boundary. Local indices 1, 2, 0
    // map through the meshlet table to 2, 0, 1, just like the indexed path.
    const auto Visible = Upload(std::array<FPulledMeshletDraw, 2>{{{}, {1, 1, 1, 57}}});
    const auto Meshlet = Upload(std::array<FPulledMeshlet, 2>{{{}, {1, 3, 3, 1}}});
    const auto Remap = Upload(std::array<std::uint32_t, 4>{0, 1, 2, 0});
    const auto Corners = Upload(std::array<std::uint32_t, 2>{0x01000000u, 0x00000002u});
    using VertexComputeTest::AddProbe;
    if (!AddProbe(RDG, Graph, Compiler, Out, FGPUSceneVertexFactory{}, {Object, Draw, Vertex, Index}, 0)
        || !AddProbe(RDG, Graph, Compiler, Out, FMeshletVertexFactory{},
                     {Object, Visible, Vertex, Meshlet, Remap, Corners}, 3)
        || !AddProbe(RDG, Graph, Compiler, Out, FDeformedVertexFactory{}, {Object, Draw, Upload(Deformed), Index}, 6))
        return false;

    Output.Retired = false;
    const auto Run = Graph.Execute(Tasks);
    const bool Submitted = RDG.WaitForSubmissions();
    Output.Retired = RHI.WaitIdle(); // A rejected graph may have submitted partial work.
    if (!Output.Retired || !Submitted || !Run || Run.GetStatus() != ERDGSubmitStatus::Accepted
        || !RHI.ReadbackBuffer(Output.Handle, std::as_writable_bytes(std::span(Actual)))) return false;
    for (std::size_t I = 0; I < 9; ++I)
    {
        const float X = std::array{3.f, 1.f, 2.f}[I % 3];
        const std::array<float, 15> Expected{
            2-2*X, 8+4*X, 16+8*X, X-8+(I >= 6 ? 4 : 0), 2*X, 4*X+(I >= 6 ? 1 : 0),
            0,1,0, -1,0,0,-1, X/4,0.5f};
        for (std::size_t J = 0; J < Expected.size(); ++J)
            if (!(std::abs(std::bit_cast<float>(Actual[I*16+J]) - Expected[J]) < 1.e-5f)) return false;
        if (Actual[I*16+15] != (I / 3 == 1 ? 57u : 31u)) return false;
    }
    return true;
}
} // namespace Maho::Tests
