// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include "ResidentGrid.h"

#include <ComputeRDG/Record.h>
#include <RenderFramework/RenderResources.h>
#include <StreamingCore/Readback.h>
#include <bit>
#include <chrono>
#include <cstdio>
#include <map>
#include <optional>
#include <thread>

namespace DuneResident
{
using FRing=Streaming::FStreamingReadbackRing;
constexpr U PixelCount=Samples*Samples;
using FWords=std::array<U,4*PixelCount+2>;
constexpr FRHIBufferDesc OutputDesc{sizeof(FWords),ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,
    ERHIMemoryUsage::GpuOnly,"Dunes.Visible"};
constexpr FRHIBufferDesc DownloadDesc{sizeof(FWords),ERHIBufferUsage::TransferDst,
    ERHIMemoryUsage::GpuToCpu,"Dunes.Sample"};

struct FSampleCS
{
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(MainRGB,NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(MainDepth,NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(OtherRGB,NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(OtherDepth,NearestClamp)
        MAHO_READ_BUFFER(MainDraws)
        MAHO_READ_BUFFER(OtherDraws)
        MAHO_WRITE_BUFFER(OutputWords)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    ivec2 q=ivec2(gl_GlobalInvocationID.xy);
    ivec2 dim=textureSize(MainRGB,0)/3;
    if (any(greaterThanEqual(q,dim))) return;
    ivec2 pixel=3*q+ivec2(1);
    int i=4*(q.x+q.y*dim.x);
    OutputWords[i]=packUnorm4x8(texelFetch(MainRGB,pixel,0));
    OutputWords[i+1]=floatBitsToUint(texelFetch(MainDepth,pixel,0).r);
    OutputWords[i+2]=packUnorm4x8(texelFetch(OtherRGB,pixel,0));
    OutputWords[i+3]=floatBitsToUint(texelFetch(OtherDepth,pixel,0).r);
    if (i==0) {
        OutputWords[4*dim.x*dim.y]=MainDraws[0];
        OutputWords[4*dim.x*dim.y+1]=OtherDraws[0];
    }
}
)glsl";
};

// Keep the copy layout fixed across joins and departures. No secondary
// image, descriptor or draw stream is declared for a single-view frame.
struct FSoloCS
{
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(MainRGB,NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(MainDepth,NearestClamp)
        MAHO_READ_BUFFER(MainDraws)
        MAHO_WRITE_BUFFER(OutputWords)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    ivec2 q=ivec2(gl_GlobalInvocationID.xy);
    ivec2 dim=textureSize(MainRGB,0)/3;
    if (any(greaterThanEqual(q,dim))) return;
    ivec2 pixel=3*q+ivec2(1);
    int i=4*(q.x+q.y*dim.x);
    OutputWords[i]=packUnorm4x8(texelFetch(MainRGB,pixel,0));
    OutputWords[i+1]=floatBitsToUint(texelFetch(MainDepth,pixel,0).r);
    OutputWords[i+2]=0u;
    OutputWords[i+3]=0u;
    if (i==0) {
        OutputWords[4*dim.x*dim.y]=MainDraws[0];
        OutputWords[4*dim.x*dim.y+1]=0u;
    }
}
)glsl";
};

struct FProbe final : IRenderFeature
{
    static constexpr U Slots=4;
    struct FPending
    {
        FRing::FTicket Ticket;
        FSnapshot Field;
        Sand::FRecipe Recipe;
        bool Rotate{},Dual{};
    };
    TCompiledShader<FSampleCS> Shader;
    TCompiledShader<FSoloCS> SoloShader;
    FRHIBufferHandle Output{};
    std::array<FRHIBufferHandle,Slots> Host{};
    std::optional<FRing> Ring;
    std::vector<FPending> Pending;
    using FKey=std::array<std::uint64_t,4>;
    std::map<FKey,FWords> Baseline;
    FRing::FTicket Draft;
    FSceneUploadStats Uploads{};
    bool Cancel{},Aborted{};
    U Completed{},PeakOutstanding{},Repeated{},SingleSamples{},ComparedRecipes{};
    bool Stress{},Dual=true;
    float Worst{};

    std::string_view GetName() const noexcept override { return "Dunes.Probe"; }
    std::int32_t GetOrder() const noexcept override { return 500; }
    bool IsRequired() const noexcept override { return true; }
    bool OnAttach(const FRenderContext& C) override
    {
        if (!C.Caps || !FitsDispatch2D<FSampleCS>(*C.Caps,{Samples,Samples})) return false;
        std::string Error;
        Shader=C.ShaderCompiler->Compile<FSampleCS>(Error);
        Require(bool(Shader),Error);
        SoloShader=C.ShaderCompiler->Compile<FSoloCS>(Error);
        Require(bool(SoloShader),Error);
        Output=C.RHI->CreateBuffer(OutputDesc);
        if (!Output.IsValid()) return false;
        for (auto& H:Host)
            if (!(H=C.RHI->CreateBuffer(DownloadDesc)).IsValid()) { OnDetach(C); return false; }
        auto Device=GetRHI();
        Ring.emplace(*Device,Host,sizeof(FWords));
        Pending.reserve(Slots);
        return true;
    }
    void OnDeviceFault() noexcept override
    {
        Ring.reset();
        Output={}; Host={}; Draft={}; Shader={}; SoloShader={};
        Pending.clear();
    }
    void OnDetach(const FRenderContext& C) noexcept override
    {
        Ring.reset();
        for (auto H:Host) if (H.IsValid()) C.RHI->DestroyBuffer(H);
        if (Output.IsValid()) C.RHI->DestroyBuffer(Output);
        OnDeviceFault();
    }

    void Begin(bool Sample,bool Reject,bool Paired)
    {
        Cancel=Reject;
        Dual=Paired;
        Aborted=false;
        Uploads={};
        Draft=Sample || Reject ? Ring->Acquire(sizeof(FWords)) : FRing::FTicket{};
        Require((!Sample && !Reject) || Draft,"readback backpressure");
    }
    void OnRecord(const FRenderFrameContext& C) override
    {
        const auto* Views=C.Blackboard->Find<FRenderViews>();
        const auto* Main=C.Blackboard->Find<FOutput>();
        const auto* Aux=C.Blackboard->Find<FCaptureOutputs>();
        if (!Views || !Main || Views->Captures.size()!=U(Dual) ||
            C.TargetExtent!=FRHIExtent2D{Side,Side} || Main->BatchCount!=1 ||
            (Dual && (!Aux || Aux->Views.size()!=1 || Aux->Views[0].BatchCount!=1)) ||
            (!Dual && Aux && !Aux->Views.empty())) return C.RequestAbort();
        Uploads=Main->Uploads;
        auto& G=C.Builder;
        const auto Result=G.ImportExternalBuffer(OutputDesc.DebugName,Output,OutputDesc);
        const auto& A=Views->Main;
        if (Dual)
        {
            const auto& B=Views->Captures[0];
            const FSampleCS::FParameters P{A.SceneColor.Texture,A.SceneDepth.Texture,B.SceneColor.Texture,
                B.SceneDepth.Texture,Main->Counts,Aux->Views[0].Counts,Result};
            if (!G.AddPass("Dunes.Observe",C.Pipelines.GetOrCreateComputePipeline(Shader),P,
                           Dispatch2D({Samples,Samples}))) return C.RequestAbort();
        }
        else
        {
            const FSoloCS::FParameters P{A.SceneColor.Texture,A.SceneDepth.Texture,Main->Counts,Result};
            if (!G.AddPass("Dunes.ObserveSolo",C.Pipelines.GetOrCreateComputePipeline(SoloShader),P,
                           Dispatch2D({Samples,Samples}))) return C.RequestAbort();
        }
        if (Draft && !ComputeRDG::RecordReadback(G,Result,Draft.Destination,DownloadDesc))
            return C.RequestAbort();
        if (Cancel) { Aborted=true; C.RequestAbort(); }
    }
    void Reject()
    {
        Require(Aborted && Draft && Ring->Cancel(Draft),"cancel abandoned copy");
        Draft={};
    }
    void Commit(const FRDGExecution& Execution,const FSnapshot& Snapshot,bool Rotated,Sand::FRecipe Recipe)
    {
        if (!Draft) return;
        Require(Ring->Commit(Draft,Execution),"commit graph copy");
        Pending.push_back({Draft,Snapshot,Recipe,Rotated,Dual});
        PeakOutstanding=std::max(PeakOutstanding,static_cast<U>(Pending.size()));
        Draft={};
    }
    void Verify(const FPending& Request,const FWords& Data)
    {
        Require(Data[4*PixelCount]==1 && Data[4*PixelCount+1]==U(Request.Dual),"view draw counts");
        if (!Request.Dual)
        {
            ++SingleSamples;
            for (U I=0; I<PixelCount; ++I)
                Require(!Data[4*I+2] && !Data[4*I+3],"stale secondary output");
        }
        for (U I=0; I<PixelCount; ++I)
        for (U View=0; View<1+U(Request.Dual); ++View)
        {
            const float Ux=(float(I%Samples)+.5f)/Samples;
            const float Uy=(float(I/Samples)+.5f)/Samples;
            const float X=View ? (Request.Rotate ? Uy : 1.f-Ux) : Ux;
            const float Y=View ? (Request.Rotate ? 1.f-Ux : 1.f-Uy) : Uy;
            Sand::FCell Cell{};
            Require(Sand::SampleAt(*Request.Field,X*Edge,Y*Edge,Cell),"sample grid");
            const U J=4*I+2*View, RGBA=Data[J];
            const float Height=(std::bit_cast<float>(Data[J+1])-Base)/HeightScale;
            Worst=std::max(Worst,std::abs(Height-Cell.Height));
            const std::array Ref{.125f+.75f*Cell.Height,.125f+.75f*Cell.Wetness,
                .875f-.5f*Cell.Height-.25f*Cell.Wetness,1.f};
            bool Match=std::abs(Height-Cell.Height)<=.00075f;
            for (U K=0; K<4; ++K)
                Match &= std::abs(int((RGBA>>(K*8))&255u)-int(std::lround(Ref[K]*255)))<=1;
            if (!Match)
            {
                std::fprintf(stderr,"Dunes step=%llu view=%u point=%g,%g actual=%g expected=%g wet=%g rgba=%08x\n",
                    static_cast<unsigned long long>(Request.Field->Step),View,X*Edge,Y*Edge,Height,
                    Cell.Height,Cell.Wetness,RGBA);
                throw std::runtime_error("surface verification");
            }
        }
        ++Completed;
        if (Stress)
        {
            const FKey Key{Request.Recipe.Crest,Request.Recipe.WetPercent,Request.Field->Step,Request.Dual};
            const auto [It,Inserted]=Baseline.try_emplace(Key,Data);
            if (!Inserted)
            {
                Require(It->second==Data,"restarted run changed sampled output words");
                ++Repeated;
            }
            else if (Request.Field->Step==1 && Request.Recipe.Crest!=Sand::FRecipe{}.Crest)
            {
                const FKey Other{Sand::FRecipe{}.Crest,Request.Recipe.WetPercent,1,Request.Dual};
                Require(Baseline.at(Other)!=Data,"recipe switch had no visual effect");
                ++ComparedRecipes;
            }
        }
    }
    void Poll()
    {
        using E=FRing::EResult;
        for (std::size_t I=Pending.size(); I-- > 0;)
        {
            FWords Data;
            auto& P=Pending[I];
            const auto Status=Ring->Poll(P.Ticket,std::as_writable_bytes(std::span(Data)));
            if (Status==E::Pending) continue;
            Require(Status==E::Ready,"readback completion");
            Verify(P,Data);
            Pending.erase(Pending.begin()+I);
        }
    }
    // End-of-test drain only. Regular frames make one nonblocking poll attempt.
    void Drain()
    {
        const auto End=std::chrono::steady_clock::now()+std::chrono::seconds(8);
        while (!Pending.empty())
        {
            Require(std::chrono::steady_clock::now()<End,"readback deadline");
            Poll();
            if (!Pending.empty()) std::this_thread::yield();
        }
    }
};
} // namespace DuneResident
