// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "Scene.h"
#include <RDG/ShaderPass.h>
#include <RenderFramework/DispatchLimits.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <VirtualShadowMap/Sampling.h>
#include <VirtualShadowMap/VirtualShadowMap.h>

#include <bit>
#include <cstdio>
#include <fstream>

namespace DuneView
{
struct FReadCS
{
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Radiance, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(PrimaryZ, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(TopZ, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(SunZ, NearestClamp)
        MAHO_INCLUDE_SHADER_PARAMETERS(VirtualShadow::FSamplingInputs, Shadows)
        MAHO_READ_BUFFER(Counters)
        MAHO_WRITE_BUFFER(OutWords)
    MAHO_END_SHADER_PARAMETERS()
    static inline const auto Source=std::string("#version 460\n#include <Maho/Parameters.glsl>\n")
        +VirtualShadow::SamplingSource()+R"glsl(
void main() {
    ivec2 q=ivec2(gl_GlobalInvocationID.xy);
    ivec2 n=textureSize(Radiance,0);
    if (any(greaterThanEqual(q,n))) return;
    int i=q.x+q.y*n.x;
    int pixels=n.x*n.y;
    vec2 uv=(vec2(q)+.5)/vec2(n);
    vec3 rgb=texelFetch(Radiance,q,0).rgb;
    float z=texelFetch(PrimaryZ,q,0).r;
    if (z==0. && all(equal(rgb,vec3(0)))) {
        vec2 p=uv*2.-1.;
        vec2 base=(p-vec2(-.03,.223))/vec2(.916,.71);
        float ao=smoothstep(.95,1.16,abs(base.x)+abs(base.y));
        rgb=mix(vec3(.022,.057,.091),vec3(.004,.011,.022),.48*length(p))
           *mix(.29,1.,ao);
    }
    OutWords[i]=packUnorm4x8(vec4(pow(max(rgb.bgr,vec3(0)),vec3(1./2.2)),1));
    OutWords[pixels+i]=floatBitsToUint(z);
    ivec2 m=textureSize(TopZ,0);
    if (any(greaterThanEqual(q,m))) return;
    int j=q.x+q.y*m.x;
    int start=2*pixels;
    int side=m.x*m.y;
    float height=texelFetch(TopZ,q,0).r;
    vec3 world=vec3((vec2(q)+.5)*2./vec2(m)-1.,height);
    float above=VsmSunVisibility(world+vec3(0,0,.035),vec3(0,0,1),vec2(q));
    float below=VsmSunVisibility(world-vec3(0,0,.035),vec3(0,0,1),vec2(q));
    OutWords[start+j]=floatBitsToUint(height);
    OutWords[start+side+j]=floatBitsToUint(texelFetch(SunZ,q,0).r);
    OutWords[start+2*side+j]=above>.99 && below<.01 ? 1u : 0u;
    if (j<6) OutWords[start+3*side+j]=Counters[j];
}
)glsl";
};

constexpr unsigned Pixels=Width*Height, Samples=Tile*Tile;
struct FFrame
{
    std::vector<std::uint32_t> Words=std::vector<std::uint32_t>(2*Pixels+3*Samples+6);
    float ViewZ(unsigned I) const { return std::bit_cast<float>(Words[Pixels+I]); }
    float TopZ(unsigned I) const { return std::bit_cast<float>(Words[2*Pixels+I]); }
    float SunZ(unsigned I) const { return std::bit_cast<float>(Words[2*Pixels+Samples+I]); }
    void Save(const char* Path) const
    {
        // Uncompressed 32-bit top-down BMP. The GPU has already encoded BGRA.
        static_assert(std::endian::native==std::endian::little);
        std::ofstream File(Path,std::ios::binary);
        const std::array<std::uint32_t,13> Header{54+4*Pixels,0,54,40,Width,0u-Height,
            1u+(32u<<16),0,4*Pixels,2835,2835,0,0};
        File.write("BM",2);
        File.write(reinterpret_cast<const char*>(Header.data()),sizeof(Header));
        File.write(reinterpret_cast<const char*>(Words.data()),4*Pixels);
        File.close();
        Require(bool(File),"BMP write failed");
    }
};

struct FProbe final : IRenderFeature
{
    FViews& View;
    explicit FProbe(FViews& Source) : View(Source) {}
    static constexpr FRHIBufferDesc Desc{(2*Pixels+3*Samples+6)*sizeof(std::uint32_t),
        ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,"Dunes.Readback"};
    FRHIBufferHandle Host{};
    TCompiledShader<FReadCS> Sample;
    std::unique_ptr<VirtualShadow::ILiveShadowMap> Map;
    std::string Error;
    std::string_view GetName() const noexcept override { return "Dunes.Measure"; }
    std::int32_t GetOrder() const noexcept override { return 500; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        if (!FitsDispatch2D<FReadCS>(*Ctx.Caps,{Width,Height})) return false;
        Sample=Ctx.ShaderCompiler->Compile<FReadCS>(Error);
        if (!Sample) return false;
        Map=VirtualShadow::CreateLive(Ctx,{8,8192,0,CollectSilhouettes(View.Rows)},Error);
        if (!Map) return false;
        Host=Ctx.RHI->CreateBuffer(Desc);
        if (!Host.IsValid()) OnDetach(Ctx);
        return Host.IsValid();
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Map) Map->Shutdown();
        Map.reset();
        if (Host.IsValid()) Ctx.RHI->DestroyBuffer(Host);
        Host={};
    }
    void OnDeviceFault() noexcept override
    {
        if (Map) Map->OnDeviceFault();
        Map.reset();
        Host={};
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& Graph=Ctx.Builder;
        const auto* Views=Ctx.Blackboard->Find<FRenderViews>();
        const auto* Sun=Ctx.Blackboard->Find<FViews::FSun>();
        const auto* Stats=Ctx.Blackboard->Find<FOutput>();
        if (!Views || !Sun || !Stats || Views->Captures.size()!=1 || !Views->Captures[0].bDepthOnly
            || Stats->Visibility.Ids.IsValid()!=View.Resolve
            || Stats->TranslucentCount.IsValid()!=View.Dust) return Ctx.RequestAbort();

        // Allocate actual pages from the overhead capture. Vertical rays
        // independently bracket each sample of the deformed terrain.
        VirtualShadow::FLiveRequest Request{};
        Request.Depth=Views->Captures[0].SceneDepth.Texture;
        Request.ClipToWorld=FVertexObjectData::Identity;
        Request.Camera={0,0,1};
        Request.Resolution.Levels=1;
        Request.Resolution.NearRadius=16;
        Request.Resolution.Border=0;
        Request.Filter.Rays=0;
        VirtualShadow::FLiveResult Pages{};
        VirtualShadow::FSamplingInputs Shadows{};
        if (!View.Pages->Import(Graph,Request.Geometry) || !Map->Record(Ctx,Request,Pages)
            || !VirtualShadow::BindSampling(Graph,Ctx.Caps->Raw,Pages.Shadows,Shadows)) return Ctx.RequestAbort();
        const auto Out=Graph.CreateTransientBuffer({Desc.SizeBytes,ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,
            ERHIMemoryUsage::GpuOnly,"Dunes.Samples"});
        const auto Read=Graph.ImportExternalBuffer(Desc.DebugName,Host,Desc,ERHIBufferState::TransferDst);
        const FReadCS::FParameters Data{Views->Main.SceneColor.Texture,Views->Main.SceneDepth.Texture,
            Request.Depth,Sun->Atlas,Shadows,Pages.Counters,Out};
        if (!Graph.AddPass("Dunes.Inspect",Ctx.Pipelines.GetOrCreateComputePipeline(Sample),
            Data,Dispatch2D({Width,Height}))) return Ctx.RequestAbort();
        if (!Graph.AddPass("Dunes.Read",[=](IRDGPassBuilder& Pass)->FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Out,ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Read,ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& P)
            {
                P.CommandList.CopyBuffer(P.GetRHIBuffer(Out),P.GetRHIBuffer(Read),Desc.SizeBytes);
            };
        },ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
};
} // namespace DuneView
