// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/View.h>
#include <RDG/ShaderPass.h>
#include <RenderFramework/DispatchLimits.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace GeometryCases
{
using namespace Maho;
using namespace Maho::GPUDriven;

constexpr unsigned Width=96, Height=48;
using EMode=ESurfaceBlend;

void Require(bool Success, const std::string& Reason)
{
    if (!Success) throw std::runtime_error(Reason);
}

// Inspect the real colour pass, its velocity, and an independent depth
// capture. A clipped triangle cannot by itself prove successful GPU culling.
struct FSampleCS
{
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Radiance, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(PrimaryZ, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(SecondaryZ, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(Motion, NearestClamp)
        MAHO_READ_BUFFER(DrawCount)
        MAHO_WRITE_BUFFER(Result)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    ivec2 q=ivec2(gl_GlobalInvocationID.xy);
    ivec2 n=textureSize(Radiance,0);
    if (any(greaterThanEqual(q,n))) return;
    int base=7*(q.y*n.x+q.x);
    Result[base]=packUnorm4x8(texelFetch(Radiance,q,0));
    Result[base+1]=floatBitsToUint(texelFetch(PrimaryZ,q,0).r);
    Result[base+2]=floatBitsToUint(texelFetch(SecondaryZ,q,0).r);
    vec4 velocity=texelFetch(Motion,q,0);
    for (int k=0;k<4;++k) Result[base+3+k]=floatBitsToUint(velocity[k]);
    if (base==0) Result[7*n.x*n.y]=DrawCount[0];
}
)glsl";
};

struct FObservation final : IRenderFeature
{
    static constexpr unsigned Size=7*Width*Height+1;
    static constexpr FRHIBufferDesc Desc{Size*sizeof(std::uint32_t),ERHIBufferUsage::TransferDst,
        ERHIMemoryUsage::GpuToCpu,"GeometryCases.Readback"};
    std::array<FRHIBufferHandle,2> Samples{};
    TCompiledShader<FSampleCS> Sample;
    bool Paired=false, ExpectResolve=false, ExpectAlpha=false, Cancel=false;

    std::string_view GetName() const noexcept override { return "GeometryCases.Measure"; }
    std::int32_t GetOrder() const noexcept override { return 500; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        if (!FitsDispatch2D<FSampleCS>(*Ctx.Caps,{Width,Height})) return false;
        std::string Error;
        Sample=Ctx.ShaderCompiler->Compile<FSampleCS>(Error);
        if (!Sample)
        {
            std::fprintf(stderr,"Sample shader: %s\n",Error.c_str());
            return false;
        }
        for (auto& Handle : Samples)
        {
            Handle=Ctx.RHI->CreateBuffer(Desc);
            if (!Handle.IsValid())
            {
                OnDetach(Ctx);
                return false;
            }
        }
        return true;
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        for (auto Handle : Samples)
            if (Handle.IsValid()) Ctx.RHI->DestroyBuffer(Handle);
        Samples={};
    }
    void OnDeviceFault() noexcept override { Samples={}; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Stats=Ctx.Blackboard->Find<FOutput>();
        const auto* Captures=Ctx.Blackboard->Find<FCaptureOutputs>();
        const auto* Views=Ctx.Blackboard->Find<FRenderViews>();
        const unsigned Cameras=Paired ? 2u : 1u;
        if (!Stats || !Views || !Captures || Views->Captures.size()!=2*Cameras-1
            || Captures->Views.size()!=Views->Captures.size()
            || Stats->Uploads.GeneratedBytes!=2*Cameras*sizeof(FVertexObjectData)) return Ctx.RequestAbort();
        for (unsigned I=0; I<Cameras; ++I)
        {
            const auto& Color=I ? Views->Captures[0] : Views->Main;
            const auto& Depth=Views->Captures[Cameras-1+I];
            const auto& Output=I ? Captures->Views[0] : *Stats;
            if (Color.bDepthOnly || !Depth.bDepthOnly || Output.BatchCount!=1
                || Output.Visibility.Ids.IsValid()!=ExpectResolve
                || Output.TranslucentCount.IsValid()!=ExpectAlpha) return Ctx.RequestAbort();
            Inspect(Ctx,I,Color,Depth,Output);
        }
        if (Cancel) Ctx.RequestAbort();
    }
    void Inspect(const FRenderFrameContext& Ctx,unsigned I,const FRenderViewResources& Color,
                 const FRenderViewResources& Depth,const FOutput& Output) const
    {
        auto& G=Ctx.Builder;
        const auto Temporary=G.CreateTransientBuffer({Desc.SizeBytes,ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,
            ERHIMemoryUsage::GpuOnly,"GeometryCases.Inspection"});
        const auto Host=G.ImportExternalBuffer(Desc.DebugName,Samples[I],Desc,ERHIBufferState::TransferDst);
        const FSampleCS::FParameters Params{Color.SceneColor.Texture,Color.SceneDepth.Texture,
            Depth.SceneDepth.Texture,Color.Velocity.Texture,
            ExpectAlpha ? Output.TranslucentCount : Output.Counts,Temporary};
        if (!G.AddPass("GeometryCases.Inspect",Ctx.Pipelines.GetOrCreateComputePipeline(Sample),
            Params,Dispatch2D({Width,Height}))) return Ctx.RequestAbort();
        if (!G.AddPass("GeometryCases.Read",[=](IRDGPassBuilder& Pass)->FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Temporary,ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Host,ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Temporary),C.GetRHIBuffer(Host),Desc.SizeBytes);
            };
        },ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }

    // This oracle uses integer screen rectangles. It does not read any
    // generated vertices, matrix values, material words or instance slots.
    void Verify(IRHI& Device, EMode Mode, unsigned Frame, bool Culled, bool Moving, bool Repaint,unsigned I=0) const
    {
        std::vector<std::uint32_t> Data(Size);
        Require(Device.ReadbackBuffer(Samples[I],std::as_writable_bytes(std::span(Data))),"readback");
        Require(Data.back()==(Culled ? 1u : 2u),"GPU draw count disagrees with frustum");
        for (unsigned K=0; K<Width*Height; ++K)
        {
            const int X=int(K%Width)-(Culled?54:0)-(Moving?6:0), Y=int(K/Width);
            const bool Right=X>=48;
            const int U=X-(Right?60:12);
            const bool Sheet=U>=0 && U<24 && Y>=15 && Y<33;
            const bool Lit=Sheet && (Mode==EMode::Opaque || U>=(Right ? 18 : Repaint ? 12 : 6));
            const bool Solid=Lit && Mode!=EMode::Translucent;
            const int Value=!Lit ? 0 : Solid ? 255 : 128;
            const std::array Expected{!Right && !Repaint ? Value : 0,Right?Value:0,!Right && Repaint ? Value : 0,Value};
            const auto* Pixel=Data.data()+K*7;
            const auto Near=[&](unsigned J,float V,float Tolerance=.0001f)
                { return std::abs(std::bit_cast<float>(Pixel[J])-V)<=Tolerance; };
            const auto Z=Solid ? .75f : 0.f;
            // The rigid word has no previous copy. A coverage program
            // using it cannot certify history, even for a surviving pixel.
            const bool History=Moving && Mode==EMode::Opaque;
            bool OK=Near(1,Z) && Near(2,Z) && Near(6,!Solid ? 0.f : History ? 1.f : -1.f);
            // Velocity is RGBA16F. Allow one binary16 step at each
            // expected magnitude, independent of the D32 comparison.
            if (Solid && History) OK &= Near(3,-.0625f,1.f/16384) && Near(4,0) && Near(5,.75f,1.f/2048);
            for (unsigned C=0; C<4; ++C)
                OK &= std::abs(int((Pixel[0]>>(8*C))&255u)-Expected[C])<=1;
            if (!OK)
            {
                std::fprintf(stderr,"Geometry frame %u camera %u pixel %u,%u RGBA %08x wanted %d,%d,%d,%d depth %g/%g wanted %g motion %g,%g,%g,%g\n",
                    Frame,I,K%Width,K/Width,Pixel[0],Expected[0],Expected[1],Expected[2],Expected[3],
                    std::bit_cast<float>(Pixel[1]),std::bit_cast<float>(Pixel[2]),Z,std::bit_cast<float>(Pixel[3]),
                    std::bit_cast<float>(Pixel[4]),std::bit_cast<float>(Pixel[5]),std::bit_cast<float>(Pixel[6]));
                throw std::runtime_error("colour/depth/velocity mismatch");
            }
        }
    }
};
} // namespace GeometryCases
