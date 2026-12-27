// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "VertexFactoryTests.h"

#include <array>
#include <cmath>

namespace Maho::Tests
{
namespace VertexFactoryTest
{
inline constexpr FRHITextureDesc RasterOutput{4, 4, 1, ERHIFormat::R8G8B8A8_UNorm,
    ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc, "VF.Raster"};

// All six draws cover every pixel. R, G, B and A independently check the
// material row, current and previous positions and the transformed normal.
template<class VF, class Build>
bool RasterProbe(IRDGService& RDG, FTaskSystem& Tasks, const IShaderCompiler& Compiler,
                 const VF& Factory, Build Fill, std::uint32_t Count, std::uint32_t First = 0)
{
    const auto Layout = FMaterialPassBindingLayout::FromParameters<FScene>(Factory, false, {.Texture2D = 0});
    if (!Layout.IsValid(false)) return false;
    std::string Code;
    Factory.EmitGlsl(EShaderStageType::Vertex, FMaterialEmitContext{}, Code);
    const std::string Vertex = "#version 460\n" + std::string(Layout.GetDeclarations()) + Code + R"glsl(
layout(location=0) out vec4 Probe;
void main() {
    FVertexFactoryOutput v = GetVertexFactoryOutput(uint(gl_VertexIndex), uint(gl_InstanceIndex));
    gl_Position = vec4(v.WorldPosition.xy, 0.5, 1.0) * uintBitsToFloat(ViewConstants[0]);
    Probe = vec4(float(v.MaterialIndex)/255.0, v.WorldPosition.z, v.PreviousWorldPosition.z, v.WorldNormal.z);
}
)glsl";
    constexpr auto Fragment = R"glsl(#version 460
layout(location=0) in vec4 Probe;
layout(location=0) out vec4 Color;
void main() { Color = Probe; }
)glsl";
    std::vector<std::uint32_t> VS, FS;
    std::string Error;
    if (!Compiler.CompileGlslStageToSpirvWithDiagnostics(Vertex, EShaderStageType::Vertex, VF::Name, VS, Error)
        || !Compiler.CompileGlslStageToSpirvWithDiagnostics(Fragment, EShaderStageType::Fragment, VF::Name, FS, Error))
    {
        std::fprintf(stderr, "VF raster probe: %s\n", Error.c_str());
        return false;
    }

    FRDGBuilder Graph(RDG);
    const auto Upload = [&Graph](const auto& Value, ERHIBufferUsage Usage)
    {
        const auto Bytes = std::as_bytes(std::span(&Value, 1));
        return Graph.CreateTransientBuffer({Bytes.size(), Usage, ERHIMemoryUsage::CpuToGpu, "VF.RasterInput"}, Bytes);
    };
    const auto Params = Fill(Graph, Upload);
    const auto View = Upload(FShaderFloat4{1, 1, 1, 1}, ERHIBufferUsage::Uniform);
    const auto Table = Upload(std::uint32_t{0}, ERHIBufferUsage::Storage);
    FRDGRenderTargetBindingSlots Slots{};
    Slots[0] = FRDGRenderTargetBinding{Graph.ImportRenderTarget(RasterOutput.DebugName), ERHILoadOp::Clear};
    FVertexInputLayout Streams;
    Factory.GetVertexInputLayout(Streams);
    const auto Setup = [&](IRDGPassBuilder& Pass, const FRHIRenderTargetLayout& Target) -> FRDGExecuteFn
    {
        const auto Inputs = Layout.PrepareGeometry(Graph.View(), Pass, Factory, Params);
        if (!Inputs || !Pass.ReadBuffer(View, ERHIBufferState::UniformRead) || !Pass.ReadBuffer(Table)) return {};
        FRHIGraphicsPipelineDesc Desc{};
        Desc.VertexShader = FRHIShaderBytecode::FromSpirV(VS);
        Desc.FragmentShader = FRHIShaderBytecode::FromSpirV(FS);
        Desc.Targets = Target;
        Desc.Layout = Layout.Layout;
        Desc.VertexBindings = Streams.Bindings;
        Desc.VertexAttributes = Streams.Attributes;
        Desc.CullMode = ERHICullMode::None;
        Desc.bDepthTest = Desc.bDepthWrite = false;
        Desc.DebugName = VF::Name;
        const auto PSO = RDG.GetOrCreateGraphicsPipeline(Desc);
        if (!PSO.IsValid()) return {};
        const auto ViewSlot = Layout.GetParameterBindings()[0].Slot;
        const auto GlobalsSlot = Layout.MaterialGlobalsUboSlot;
        const auto TableSlot = Layout.MaterialParamSsboSlot;
        return [=](const FRDGPassContext& Ctx)
        {
            auto& Cmd = Ctx.CommandList;
            Cmd.BindPipeline(PSO);
            Cmd.BindUniformBuffer(ViewSlot, Ctx.GetRHIBuffer(View));
            Cmd.BindUniformBuffer(GlobalsSlot, Ctx.GetRHIBuffer(View));
            Cmd.BindStorageBuffer(TableSlot, Ctx.GetRHIBuffer(Table));
            Inputs->Bind(Ctx);
            if constexpr (std::is_same_v<VF, FSpriteVertexFactory>) Cmd.Draw(Count, 1, 0, First);
            else Cmd.DrawIndexed(Count, 1, 0, 0, First);
        };
    };
    if (!Graph.AddPass(VF::Name, Slots, Setup)) return false;
    const auto Run = Graph.Execute(Tasks);
    if (!RDG.WaitForSubmissions() || !Run) return false;
    std::vector<std::byte> Pixels;
    std::uint32_t W{}, H{};
    if (!RDG.ReadbackRenderTarget(RasterOutput.DebugName, Run.Slot, W, H, Pixels)
        || W != 4 || H != 4 || Pixels.size() != 64) return false;
    constexpr std::array Expected{73, 64, 191, 255};
    for (std::size_t I = 0; I < Pixels.size(); ++I)
    {
        if (std::abs(std::to_integer<int>(Pixels[I]) - Expected[I % 4]) > 1)
        {
            std::fprintf(stderr, "%.*s pixel byte %zu: %d, expected %d\n", static_cast<int>(VF::Name.size()),
                VF::Name.data(), I, std::to_integer<int>(Pixels[I]), Expected[I % 4]);
            return false;
        }
    }
    return true;
}
} // namespace VertexFactoryTest

inline bool CheckVertexRaster(IRDGService& RDG, IRHI& RHI, const IShaderCompiler& Compiler, FTaskSystem& Tasks)
{
    using namespace VertexFactoryTest;
    using U = ERHIBufferUsage;
    constexpr FRHITextureDesc Heights{2, 2, 1, ERHIFormat::R8G8B8A8_UNorm,
        ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst, "VF.Heights"};
    if (!RDG.CreateOrResizeRenderTarget(RasterOutput.DebugName, RasterOutput)) return false;
    const auto Map = RHI.CreateTexture(Heights);
    struct FRelease
    {
        IRDGService& Graphs;
        IRHI& Device;
        FRHITextureHandle Texture;
        ~FRelease()
        {
            if (Texture.IsValid()) Device.DestroyTexture(Texture);
            (void)Graphs.DestroyRenderTarget(RasterOutput.DebugName);
        }
    } Release{RDG, RHI, Map};
    std::array<std::byte, 16> Texels{};
    Texels.fill(std::byte{64});
    if (!Map.IsValid() || !RHI.UploadTextureBlocking(Map, Texels)) return false;
    FVertexObjectData Object;
    Object.World[14] = .25f;
    Object.PreviousWorld[14] = .75f;
    Object.MaterialIndex = 73;
    std::array<FPulledVertex, 3> Triangle{};
    Triangle[0].Position = {-1, -1, 0};
    Triangle[1].Position = {3, -1, 0};
    Triangle[2].Position = {-1, 3, 0};
    for (auto& V : Triangle) V.Normal = {0, 0, 1};
    const std::array Indices{0u, 1u, 2u};
    const auto Probe = [&](const auto& Factory, auto Fill, std::uint32_t Count, std::uint32_t First = 0)
    {
        if (RasterProbe(RDG, Tasks, Compiler, Factory, Fill, Count, First)) return true;
        std::fprintf(stderr, "Raster probe failed: %.*s\n", static_cast<int>(Factory.Name.size()), Factory.Name.data());
        return false;
    };
    if (!Probe(FLocalVertexFactory{}, [&](auto&, auto Buffer)
        {
            return FLocalVertexParameters{Buffer(Triangle, U::Vertex), Buffer(Indices, U::Index), Buffer(Object, U::Uniform)};
        }, 3)) return false;
    if (!Probe(FInstancedVertexFactory{}, [&](auto&, auto Buffer)
        {
            return FInstancedVertexParameters{Buffer(Triangle, U::Vertex), Buffer(Indices, U::Index),
                Buffer(std::array{FVertexObjectData{}, Object}, U::Storage)};
        }, 3, 1)) return false;
    if (!Probe(FSkinVertexFactory{}, [&](auto&, auto Buffer)
        {
            struct FSkinInput
            {
                FPulledVertex Base;
                std::array<std::uint16_t, 4> Bones{};
                std::array<std::uint16_t, 4> Weights{65535, 0, 0, 0};
            };
            static_assert(sizeof(FSkinInput) == 64);
            std::array<FSkinInput, 3> Skin{};
            for (std::size_t I = 0; I < Skin.size(); ++I) Skin[I].Base = Triangle[I];
            FVertexObjectData Rigid;
            Rigid.MaterialIndex = Object.MaterialIndex;
            return FSkinVertexParameters{Buffer(Skin, U::Vertex), Buffer(Indices, U::Index), Buffer(Rigid, U::Uniform),
                Buffer(Object.World, U::Storage), Buffer(Object.PreviousWorld, U::Storage)};
        }, 3)) return false;
    if (!Probe(FSplineVertexFactory{}, [&](auto&, auto Buffer)
        {
            FSplineVertexData Curve;
            Curve.Current.Start = {-1, 0, .25f};
            Curve.Current.End = {3, 0, .25f};
            Curve.Current.StartTangent = Curve.Current.EndTangent = {4, 0, 0};
            Curve.Current.Min = -1;
            Curve.Current.InverseLength = .25f;
            Curve.Previous = Curve.Current;
            Curve.Previous.Start[2] = Curve.Previous.End[2] = .75f;
            FVertexObjectData Rigid;
            Rigid.MaterialIndex = Object.MaterialIndex;
            return FSplineVertexParameters{Buffer(Triangle, U::Vertex), Buffer(Indices, U::Index),
                Buffer(Rigid, U::Uniform), Buffer(Curve, U::Uniform)};
        }, 3)) return false;
    if (!Probe(FSpriteVertexFactory{}, [&](auto&, auto Buffer)
        {
            FSpriteVertexData Sprite;
            Sprite.Current = {{-1, -1}, {2, 0}, {0, 2}, .25f};
            Sprite.Previous = Sprite.Current;
            Sprite.Previous.Depth = .75f;
            Sprite.MaterialIndex = Object.MaterialIndex;
            return FSpriteVertexParameters{Buffer(std::array{FSpriteVertexData{}, Sprite}, U::Storage)};
        }, 6, 1)) return false;
    return Probe(FLandscapeVertexFactory{}, [&](auto& Graph, auto Buffer)
    {
        FLandscapeVertexData Tile;
        Tile.Object.MaterialIndex = Object.MaterialIndex;
        Tile.Object.World[12] = Tile.Object.World[13] = -1;
        Tile.Object.PreviousWorld[14] = .5f;
        Tile.Spacing = {2, 2};
        return FLandscapeVertexParameters{Buffer(std::array{0u, 1u, 2u, 2u, 1u, 3u}, U::Index),
            Graph.ImportExternalTexture(Heights.DebugName, Map, Heights), Buffer(Tile, U::Uniform)};
    }, 6);
}
} // namespace Maho::Tests
