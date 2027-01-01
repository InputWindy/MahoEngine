// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/ShaderPass.h>
#include <RenderFramework/DispatchLimits.h>
#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace ComputeForwardCases
{
using namespace Maho;
constexpr FRHIExtent2D Size{160,96};
enum class EFrame { Background, Loose, Pressed };

inline void Check(bool Ok, const char* Message)
{
    if (!Ok) throw std::runtime_error(Message);
}

// Diagnostic readback only. Both traits publish the same scene resources.
struct FInspectCS
{
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Scene, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(SceneZ, NearestClamp)
        MAHO_WRITE_BUFFER(Result)
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    ivec2 q=ivec2(gl_GlobalInvocationID.xy);
    ivec2 n=textureSize(Scene,0);
    if (any(greaterThanEqual(q,n))) return;
    int i=2*(q.x+n.x*q.y);
    Result[i]=packUnorm4x8(texelFetch(Scene,q,0));
    Result[i+1]=floatBitsToUint(texelFetch(SceneZ,q,0).r);
}
)glsl";
};

struct FObservation final : IRenderFeature
{
    static constexpr auto Words = 2u*Size.Width*Size.Height;
    static constexpr FRHIBufferDesc Readback{Words*sizeof(std::uint32_t),ERHIBufferUsage::TransferDst,
        ERHIMemoryUsage::GpuToCpu,"ComputeForward.Readback"};
    TCompiledShader<FInspectCS> Shader;
    FRHIBufferHandle Buffer{};

    std::string_view GetName() const noexcept override { return "Test.ForwardInspect"; }
    std::int32_t GetOrder() const noexcept override { return 500; }
    bool IsRequired() const noexcept override { return true; }
    FRenderRequirements GetRequirements() const noexcept override
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinStorageBufferRange = Readback.SizeBytes;
        return R;
    }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        if (!Ctx.Caps || !Ctx.RHI || !Ctx.ShaderCompiler || !FitsDispatch2D<FInspectCS>(*Ctx.Caps,Size)) return false;
        std::string Error;
        auto Program = Ctx.ShaderCompiler->Compile<FInspectCS>(Error);
        if (!Program) throw std::runtime_error(Error);
        const auto Created = Ctx.RHI->CreateBuffer(Readback);
        if (!Created.IsValid()) return false;
        Shader = std::move(Program);
        Buffer = Created;
        return true;
    }
    void OnDeviceFault() noexcept override { Buffer={}; Shader={}; }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Buffer.IsValid()) Ctx.RHI->DestroyBuffer(Buffer);
        OnDeviceFault();
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Views = Ctx.Blackboard->Find<FRenderViews>();
        if (!Views || !Views->Main.SceneDepth.ReverseZ || Views->Main.bDepthOnly
            || Ctx.TargetExtent!=Size) return Ctx.RequestAbort();
        auto& G = Ctx.Builder;
        const auto RGB = Views->Main.SceneColor.Texture, Z = Views->Main.SceneDepth.Texture;
        const auto ColorDesc = G.GetTextureDesc(RGB), DepthDesc = G.GetTextureDesc(Z);
        if (!ColorDesc || !DepthDesc || ColorDesc->Format!=ERHIFormat::R16G16B16A16_SFloat
            || DepthDesc->Format!=ERHIFormat::D32_SFloat || DepthDesc->Width!=Size.Width
            || DepthDesc->Height!=Size.Height || ColorDesc->Width!=Size.Width
            || ColorDesc->Height!=Size.Height) return Ctx.RequestAbort();
        const auto Temp = G.CreateTransientBuffer({Readback.SizeBytes,
            ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,ERHIMemoryUsage::GpuOnly,"ComputeForward.Pixels"});
        const auto Host = G.ImportExternalBuffer(Readback.DebugName,Buffer,Readback,ERHIBufferState::TransferDst);
        const FInspectCS::FParameters Params{RGB,Z,Temp};
        if (!G.AddPass("ComputeForward.Inspect",Ctx.Pipelines.GetOrCreateComputePipeline(Shader),
                       Params,Dispatch2D(Size))) return Ctx.RequestAbort();
        if (!G.AddPass("ComputeForward.Copy",[Temp,Host](IRDGPassBuilder& Pass)->FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Temp,ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Host,ERHIBufferState::TransferDst)) return {};
            return [Temp,Host](const FRDGPassContext& C)
            {
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Temp),C.GetRHIBuffer(Host),Readback.SizeBytes);
            };
        },ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }

    void Verify(IRHI& Device, EFrame Frame, const char* Path) const
    {
        std::vector<std::uint32_t> Pixels(Words);
        Check(Device.ReadbackBuffer(Buffer,std::as_writable_bytes(std::span(Pixels))),"forward readback");
        // Independent analytic raster. Each 32x32 cell contains a 16x16
        // marker pushed right by 8 pixels for loose snow, 4 under the
        // footprint, and 5 at the flake contact. The underlying receiver
        // must reappear at vacated pixels and after detaching the adapter.
        for (unsigned Y=0; Y<Size.Height; ++Y)
        for (unsigned X=0; X<Size.Width; ++X)
        {
            const bool Middle = Frame==EFrame::Pressed && Y/32==1;
            const bool Foot = Middle && X/32==1;
            const bool Flake = Middle && X/32==3;
            const unsigned Left = Foot ? 12 : Flake ? 13 : 16;
            const bool Snow = Frame!=EFrame::Background && X%32>=Left && X%32<Left+16
                && Y%32>=8 && Y%32<24;
            const auto Expected = !Snow ? std::array{32,64,96,255}
                : Foot ? std::array{128,255,115,255}
                : Flake ? std::array{159,153,166,255}
                : std::array{255,0,242,255};
            const float ExpectedZ = !Snow ? .0625f : Foot ? .25f : Flake ? .3125f : .5f;
            const auto Offset = 2*(Y*Size.Width+X);
            const auto Color = Pixels[Offset];
            const float Depth = std::bit_cast<float>(Pixels[Offset+1]);
            bool Match = std::abs(Depth-ExpectedZ)<.00001f;
            for (unsigned I=0; I<4; ++I)
                Match &= std::abs(int((Color>>(8*I))&255u)-Expected[I])<=1;
            if (!Match)
            {
                std::fprintf(stderr,"%s frame %u pixel %u,%u RGBA %08x expected %d %d %d %d depth %g expected %g\n",
                    Path,unsigned(Frame),X,Y,Color,Expected[0],Expected[1],Expected[2],Expected[3],Depth,ExpectedZ);
                throw std::runtime_error("forward colour, position or depth did not match the independent reference");
            }
        }
    }
};
}
