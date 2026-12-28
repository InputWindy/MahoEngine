// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/MaterialTemplates.h>
#include <Material/VertexFactories.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::Tests
{
namespace VertexFactoryTest
{
// Give the pass storage slot zero. Meshlet then exactly fills the remaining
// seven slots with six geometry buffers and the material table.
MAHO_BEGIN_SHADER_PARAMETERS(FView)
    MAHO_READ_BUFFER(ProbeView)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FCompute)
    MAHO_WRITE_BUFFER(ProbeResult)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FCollision)
    MAHO_READ_BUFFER(VFObjects)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FExcess)
    MAHO_READ_BUFFER(ProbeView)
    MAHO_READ_BUFFER(ProbeHistory)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FScene)
    MAHO_UNIFORM_BUFFER(ViewConstants, 4)
MAHO_END_SHADER_PARAMETERS()

inline bool Compile(const IShaderCompiler& Compiler, const IMaterialVertexFactory& VF, EShaderStageType Stage)
{
    const bool Compute = Stage == EShaderStageType::Compute;
    const auto Layout = Compute ? FMaterialPassBindingLayout::FromParameters<FCompute>(VF, false)
                                : FMaterialPassBindingLayout::FromParameters<FView>(VF, false);
    const auto Pass = Layout.GetParameterBindings();
    const auto Fields = VF.GetParameterFields();
    const auto Geometry = Layout.GetVertexParameterBindings();
    if (!Layout.IsValid(false) || Pass.size() != 1 || !Pass[0].Active || Pass[0].Slot != 0
        || Geometry.size() != Fields.size()) return false;
    std::uint32_t NextStorage = 1;
    for (std::size_t I = 0; I < Fields.size(); ++I)
    {
        if (!Geometry[I].Active || Layout.GetDeclarations().find(Fields[I].Name) == std::string_view::npos)
            return false;
        if (Fields[I].Kind == EShaderField::ReadBuffer && Geometry[I].Slot != NextStorage++) return false;
    }
    if (Layout.MaterialParamSsboSlot != NextStorage || Layout.Layout.StorageBufferBindingCount != NextStorage + 1)
        return false;

    std::string Code;
    VF.EmitGlsl(Stage, FMaterialEmitContext{}, Code);
    if (Code.empty()) return false;
    std::string Source = "#version 460\n";
    Source += Layout.GetDeclarations();
    Source += Code;
    // Keep every member of the standard output observable after optimization.
    Source += R"glsl(
vec4 ProbeVertex(FVertexFactoryOutput v) {
    return vec4(v.WorldPosition + v.PreviousWorldPosition + v.WorldNormal, float(v.MaterialIndex))
         + v.WorldTangent + vec4(v.UV0, v.UV0);
}
)glsl";
    Source += Compute ? R"glsl(
layout(local_size_x=1) in;
void main() {
    uvec3 id = gl_GlobalInvocationID;
    vec4 value = ProbeVertex(GetVertexFactoryOutput(id.x, id.y));
    uint index = id.x + gl_NumWorkGroups.x * (id.y + gl_NumWorkGroups.y * id.z);
    ProbeResult[index] = floatBitsToUint(dot(value, vec4(1.0)));
}
)glsl" : R"glsl(
void main() {
    gl_Position = ProbeVertex(GetVertexFactoryOutput(uint(gl_VertexIndex), uint(gl_InstanceIndex)))
                * uintBitsToFloat(ProbeView[0]);
}
)glsl";
    std::vector<std::uint32_t> Words;
    std::string Diagnostic;
    if (Compiler.CompileGlslStageToSpirvWithDiagnostics(Source, Stage, VF.GetName(), Words, Diagnostic)
        && !Words.empty()) return true;
    std::fprintf(stderr, "Vertex factory %.*s (%s) failed\n%s\n", static_cast<int>(VF.GetName().size()),
                 VF.GetName().data(), ToString(Stage), Diagnostic.c_str());
    return false;
}

template<class T>
bool Check(const IShaderCompiler& Compiler, const T& VF, bool Pulling = false)
{
    if (VF.GetName().empty() || !VF.GetCodeHash().IsValid() || VF.GetCodeHash() != T{}.GetCodeHash()
        || !std::ranges::equal(VF.GetParameterFields(), GetShaderFields<typename T::FParameters>())) return false;
    FVertexInputLayout Layout;
    VF.GetVertexInputLayout(Layout);
    if (Pulling && (!Layout.Bindings.empty() || !Layout.Attributes.empty())) return false;
    if constexpr (requires { T::Streams; T::Inputs; })
    {
        if (Layout.Bindings.size() != T::Streams.size() || Layout.Attributes.size() != T::Inputs.size())
            return false;
    }
    for (const auto& A : Layout.Attributes)
    {
        const auto B = std::ranges::find(Layout.Bindings, A.Binding, &FRHIVertexBinding::Binding);
        if (B == Layout.Bindings.end() || A.Offset >= B->Stride
            || std::ranges::count(Layout.Attributes, A.Location, &FRHIVertexAttribute::Location) != 1) return false;
    }
    return Compile(Compiler, VF, EShaderStageType::Vertex)
        && (!Pulling || Compile(Compiler, VF, EShaderStageType::Compute));
}
// Inspect the generated source before any optimization can discard a fetch.
template<template<EQuantizedFetch> class Factory>
bool CheckQuantized(const IShaderCompiler& Compiler)
{
    const Factory<EQuantizedFetch::Position> Depth;
    const Factory<EQuantizedFetch::PositionUV> Clip;
    const Factory<EQuantizedFetch::Surface> Full;
    const auto HasPlanes = [](const auto& VF, bool UV, bool Basis)
    {
        std::string Code;
        VF.EmitGlsl(EShaderStageType::Vertex, FMaterialEmitContext{}, Code);
        return Code.find("unpackUnorm2x16") != Code.npos
            && (Code.find("unpackHalf2x16") != Code.npos) == UV
            && (Code.find("unpackSnorm2x16") != Code.npos) == Basis
            && (Code.find("VFQuantizedTangent") != Code.npos) == Basis;
    };
    return Check(Compiler, Depth) && Check(Compiler, Clip) && Check(Compiler, Full)
        && Depth.GetCodeHash() != Clip.GetCodeHash() && Depth.GetCodeHash() != Full.GetCodeHash()
        && HasPlanes(Depth, false, false) && HasPlanes(Clip, true, false) && HasPlanes(Full, true, true);
}
} // namespace VertexFactoryTest

inline bool CheckVertexFactories(const IShaderCompiler& Compiler)
{
    using VertexFactoryTest::Check;
    const auto Duplicate = FMaterialPassBindingLayout::FromParameters<VertexFactoryTest::FCollision>(FGPUSceneVertexFactory{}, false);
    const auto Overflow = FMaterialPassBindingLayout::FromParameters<VertexFactoryTest::FExcess>(FMeshletVertexFactory{}, false);
    return !Duplicate.IsValid(false) && !Duplicate.GetError().empty()
        && !Overflow.IsValid(false) && !Overflow.GetError().empty()
        && Check(Compiler, FLocalVertexFactory{}) && Check(Compiler, FInstancedVertexFactory{})
        && Check(Compiler, FSkinVertexFactory{}) && Check(Compiler, FSkinSurfaceVertexFactory{})
        && Check(Compiler, FSplineVertexFactory{})
        && Check(Compiler, FSpriteVertexFactory{}) && Check(Compiler, FLandscapeVertexFactory{})
        && Check(Compiler, FGPUSceneVertexFactory{}, true) && Check(Compiler, FMeshletVertexFactory{}, true)
        && Check(Compiler, FDeformedVertexFactory{}, true)
        && VertexFactoryTest::CheckQuantized<TQuantizedVertexFactory>(Compiler)
        && VertexFactoryTest::CheckQuantized<TQuantizedSplineFactory>(Compiler)
        && Check(Compiler, FQuantizedGPUSceneFactory{}, true)
        && Check(Compiler, TSkinDepthFactory<false>{}) && Check(Compiler, TSkinDepthFactory<true>{})
        && Check(Compiler, TLandscapeDepthFactory<false>{}) && Check(Compiler, TLandscapeDepthFactory<true>{});
}

// Exercise the dynamic material path without submitting an incomplete draw.
inline bool CheckVertexInputs(IRDGService& RDG)
{
    const FLocalVertexFactory Factory;
    const auto Layout = FMaterialPassBindingLayout::FromParameters<VertexFactoryTest::FScene>(Factory, false);
    if (!Layout.IsValid(false) || !Layout.Matches(Factory) || Layout.Matches(FInstancedVertexFactory{})
        || Layout.GetParameterBindings().size() != 1 || Layout.GetParameterBindings()[0].Slot != 0
        || Layout.GetVertexParameterBindings().size() != 1 || Layout.GetVertexParameterBindings()[0].Slot != 1
        || Layout.MaterialGlobalsUboSlot != 2) return false;

    enum class ECase { Valid, MissingIndex, ShortVertex, ShortUniform, WrongLayout, ForeignBuffer };
    FRDGBuilder Other(RDG);
    const FVertexObjectData Data{};
    const auto Bytes = std::as_bytes(std::span(&Data, 1));
    const auto Foreign = Other.CreateTransientBuffer({Bytes.size(), ERHIBufferUsage::Uniform,
        ERHIMemoryUsage::CpuToGpu, "VF.Other"}, Bytes);
    if (!Foreign.IsValid()) return false;

    for (const auto Case : {ECase::Valid, ECase::MissingIndex, ECase::ShortVertex, ECase::ShortUniform,
                            ECase::WrongLayout, ECase::ForeignBuffer})
    {
        FRDGBuilder Graph(RDG);
        const auto Make = [&](ERHIBufferUsage Usage, std::size_t Size)
        {
            return Graph.CreateTransientBuffer({Size, Usage, ERHIMemoryUsage::CpuToGpu, "VF.Input"}, Bytes.first(Size));
        };
        FLocalVertexParameters P{
            Make(ERHIBufferUsage::Vertex, Case == ECase::ShortVertex ? 44u : 48u),
            Make(ERHIBufferUsage::Index, 4),
            Make(ERHIBufferUsage::Uniform, Case == ECase::ShortUniform ? 128u : Bytes.size())
        };
        if (!P.Vertices.IsValid() || !P.Indices.IsValid() || !P.VFObject.IsValid()) return false;
        if (Case == ECase::MissingIndex) P.Indices = {};
        if (Case == ECase::ForeignBuffer) P.VFObject = Foreign;
        bool Attempted = false;
        bool Prepared = false;
        const bool Added = Graph.AddPass("VF.Prepare", [&](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            Attempted = true;
            if (Case == ECase::WrongLayout)
            {
                const auto Wrong = FMaterialPassBindingLayout::FromParameters<VertexFactoryTest::FScene>(
                    FInstancedVertexFactory{}, false);
                Prepared = Wrong.PrepareGeometry(Graph.View(), Pass, Factory, P).has_value();
                return {};
            }
            auto Inputs = Layout.PrepareGeometry(Graph.View(), Pass, Factory, P);
            Prepared = Inputs.has_value();
            if (!Inputs) return {};
            return [Frozen = *Inputs](const FRDGPassContext& Context) { Frozen.Bind(Context); };
        });
        if (!Attempted || Prepared != (Case == ECase::Valid) || Added != Prepared) return false;
        Graph.Abort();
    }
    return true;
}
} // namespace Maho::Tests
