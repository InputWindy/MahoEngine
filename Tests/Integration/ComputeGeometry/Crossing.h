// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "ParticleScene.h"

namespace ParticleDraw
{
// Two overlapping 32x16 banks and one extra particle on the far side of
// the final merge boundary. A camera looking the other way reverses Z.
constexpr U Bank=512, CrossingCount=2*Bank+1;
struct FCrossStep
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Old)
        MAHO_WRITE_BUFFER(Next)
        MAHO_SHADER_VALUE(U, Tick)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i>=1025u) return;
    uint tile=i%512u;
    float z=i==1024u ? .875 : tile%3u==0u ? .5 : ((i<512u)==((tile&1u)==0u) ? .75 : .25);
    if (Params.Tick==2u) z=1.-uintBitsToFloat(Old[i]);
    if (Params.Tick==3u || (Params.Tick==4u && i%5u!=0u)) z=0.;
    Next[i]=floatBitsToUint(z);
}
)glsl";
};

struct FCrossDecode
{
    static bool Accept(const Columns::FLayout& Layout,U Count,std::uint64_t Step)
    {
        return Step && Layout.Columns()==1 && Layout.Capacity()==Count && Count==CrossingCount
            && Layout.Bytes()==Count*sizeof(U);
    }
    static constexpr auto Source=R"glsl(
bool DecodeParticle(uint i,bool prior,out uvec4 id,out mat4 world,out uint word) {
    float z=uintBitsToFloat(prior ? Previous[i] : Columns[i]);
    if (z==0.) return false;
    uint tile=i%512u;
    vec2 xy=vec2(2u+4u*(tile%32u),4u+8u*(tile/32u))/64.-1.;
    id=uvec4(i,Params.StepLo>=4u ? 2u : 1u,0,0);
    word=255u<<(8u*(i/512u));
    world=mat4(2./64.,0,0,0, 0,4./64.,0,0, 0,0,1,0, xy,z,1);
    return true;
}
)glsl";
};

// Tighten the Z range around each planar particle on the device. A view
// that still orders by immutable centres must reject this operation.
struct FUpdateBounds final : IGeometryOperation
{
    struct FKernel
    {
        static constexpr FShaderGroupSize GroupSize{64,1,1};
        MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
            MAHO_READ_BUFFER(Objects)
            MAHO_READ_BUFFER(Base)
            MAHO_WRITE_BUFFER(Next)
        MAHO_END_SHADER_PARAMETERS()
        static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i>=1025u) return;
    uint b=16u*i;
    uint z=Objects[36u*Base[b+8u]+14u];
    for (uint k=0u;k<16u;++k)
        Next[b+k]=k==2u ? z : k==6u ? floatBitsToUint(.001) : Base[b+k];
}
)glsl";
    };
    TCompiledShader<FKernel> Kernel;
    EGeometryStream Outputs() const noexcept override { return EGeometryStream::Candidates; }
    bool Record(const FRenderFrameContext& C,const FGeometryStreams& In,const FGeometryStreams& Out) const override
    {
        const FKernel::FParameters P{In.Objects,In.Candidates,Out.Candidates};
        return In.CandidateCount==CrossingCount && Out.CandidateCount==CrossingCount
            && C.Builder.AddPass("ParticleDraw.Bounds",C.Pipelines.GetOrCreateComputePipeline(Kernel),P,
                Dispatch2D({CrossingCount,1}));
    }
};

// First reject a provider that declares no writes. In a separate graph
// use explicit out-of-range IDs, including IDs whose byte offset would
// wrap back to a real candidate without a check before multiplication.
struct FBadOrder final : ITranslucentOrder
{
    struct FKernel
    {
        static constexpr FShaderGroupSize GroupSize{64,1,1};
        MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
            MAHO_READ_BUFFER(Indices)
            MAHO_WRITE_BUFFER(Next)
        MAHO_END_SHADER_PARAMETERS()
        static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i<1025u) Next[i]=(i&1u)!=0u ? ~0u : Indices[i]+0x10000000u;
}
)glsl";
    };
    TCompiledShader<FKernel> Kernel;
    mutable bool Called{};
    bool InvalidIDs{};
    bool Record(const FRenderFrameContext& C,const FOrderInputs& In,FRDGBufferHandle Out) const override
    {
        Called=true;
        if (!InvalidIDs) return true;
        return In.Count==CrossingCount && C.Builder.AddPass("ParticleDraw.InvalidIDs",
            C.Pipelines.GetOrCreateComputePipeline(Kernel),FKernel::FParameters{In.Indices,Out},
            Dispatch2D({In.Count,1}));
    }
};

struct FCrossing final : IRenderFeature
{
    FUpdateBounds Bounds;
    FBadOrder Bad;
    bool Omit{}, CPUCapture{};
    using FProject=TParticleDrawShader<FCrossDecode>;
    using FOperation=TDeviceParticles<FCrossDecode>;
    TCompiledShader<FCrossStep> Advance;
    TCompiledShader<FProject> Project;
    FDeviceDepthOrder Order;
    static constexpr FRHIBufferDesc Desc{CrossingCount*sizeof(U),ERHIBufferUsage::Storage,
        ERHIMemoryUsage::GpuOnly,"ParticleDraw.Crossing"};
    std::array<FRHIBufferHandle,2> Buffers{};
    std::optional<ComputeRDG::FBufferState> State;
    const Columns::FLayout Layout{CrossingCount,std::array{1u}};
    std::shared_ptr<const FScene> Scene;
    FParticleSlots Slots;
    FView Back;
    std::array<const IGeometryOperation*,2> Operations{};
    U Tick{};

    std::string_view GetName() const noexcept override { return "ParticleDraw.Crossing"; }
    std::int32_t GetOrder() const noexcept override { return -1; }
    bool OnAttach(const FRenderContext& C) override
    {
        Scene=Publish(false,CrossingCount);
        Slots=FParticleSlots::Open(Scene);
        Require(Slots.Count()==CrossingCount,"crossing slot binding");
        std::string Error;
        Advance=C.ShaderCompiler->Compile<FCrossStep>(Error);
        Require(bool(Advance),Error);
        Project=C.ShaderCompiler->Compile<FProject>(Error);
        Require(bool(Project),Error);
        Bounds.Kernel=C.ShaderCompiler->Compile<FUpdateBounds::FKernel>(Error);
        Require(bool(Bounds.Kernel),Error);
        Bad.Kernel=C.ShaderCompiler->Compile<FBadOrder::FKernel>(Error);
        Require(bool(Bad.Kernel),Error);
        Require(Order.Initialize(*C.ShaderCompiler,Error),Error);
        for (auto& B : Buffers)
        {
            B=C.RHI->CreateBuffer(Desc);
            if (!B.IsValid()) { OnDetach(C); return false; }
        }
        State.emplace(Buffers,Desc);
        return true;
    }
    void OnDetach(const FRenderContext& C) noexcept override
    {
        for (auto B : Buffers) if (B.IsValid()) C.RHI->DestroyBuffer(B);
        OnDeviceFault();
    }
    void OnDeviceFault() noexcept override { State.reset(); Buffers={}; }
    void OnRecord(const FRenderFrameContext& C) override
    {
        auto& G=C.Builder;
        const std::array<U,CrossingCount> Zeros{};
        const auto Seed=Tick==1 ? std::as_bytes(std::span(Zeros)) : std::span<const std::byte>{};
        Columns::FTransition Pair;
        const auto Record=[&](const ComputeRDG::FBufferStep& Step)
        {
            const Columns::FRecording Inputs{G,C.Caps->Raw,Step,Layout};
            auto Open=Columns::OpenStep(Inputs);
            if (!Open || !Open->Dispatch<FCrossStep>("ParticleDraw.Advance",C.Pipelines.GetOrCreateComputePipeline(Advance),
                {Step.Previous,Step.Candidate,Tick})) return false;
            Pair=Columns::FTransition::Capture(Inputs);
            return Pair.BelongsTo(G);
        };
        if (!State->RecordRDG(G,Tick-1,Tick,Seed,Record).IsValid()) return C.RequestAbort();
        auto& Board=*C.Blackboard;
        Operations[0]=&Board.Emplace<FOperation>(Slots,std::move(Pair),C.Pipelines.GetOrCreateComputePipeline(Project));
        Operations[1]=&Bounds;
        auto& Main=Board.Emplace<FView>();
        Main.Scene=Scene;
        Main.DirectCamera={0,0,2};
        Main.Operations=Operations;
        Main.TranslucentOrder=&Order;
        Back.Scene=Scene;
        Back.TranslucentOrder=CPUCapture ? nullptr : &Order;
        Bad.InvalidIDs=Tick==5;
        if (Omit || Bad.InvalidIDs) Back.TranslucentOrder=&Bad;
        Back.DirectCamera={0,0,-1};
        Back.ViewProjection={1,0,0,0, 0,1,0,0, 0,0,-1,0, 0,0,1,1};
        Board.Emplace<FCaptures>(FCaptures{{&Back,1}});
        auto& Temporal=Board.Emplace<FTemporalViews>();
        auto ProjectView=[&](FTemporalProjection& P,const FView& V)
        {
            P.GraphId=G.GetGraphId();
            P.StableViewProjection=P.RasterViewProjection=P.PreviousViewProjection=V.ViewProjection;
        };
        ProjectView(Temporal.Main,Main);
        ProjectView(Temporal.Captures.emplace_back(),Back);
    }
};

struct FCrossRead
{
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Front,NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(Back,NearestClamp)
        MAHO_READ_BUFFER(FrontCount)
        MAHO_READ_BUFFER(BackCount)
        MAHO_WRITE_BUFFER(Words)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    ivec2 q=ivec2(gl_GlobalInvocationID.xy);
    ivec2 n=textureSize(Front,0);
    if (any(greaterThanEqual(q,n))) return;
    int k=q.y*n.x+q.x;
    Words[k*2]=packUnorm4x8(texelFetch(Front,q,0));
    Words[k*2+1]=packUnorm4x8(texelFetch(Back,q,0));
    if (k==0) { Words[n.x*n.y*2]=FrontCount[0]; Words[n.x*n.y*2+1]=BackCount[0]; }
}
)glsl";
};

struct FCrossProbe final : IRenderFeature
{
    static constexpr U Size=2*(Pixels+1);
    static constexpr FRHIBufferDesc Desc{Size*sizeof(U),ERHIBufferUsage::TransferDst,
        ERHIMemoryUsage::GpuToCpu,"ParticleDraw.CrossCheck"};
    TCompiledShader<FCrossRead> Shader;
    std::array<FRHIBufferHandle,5> Hosts{};
    const FCrossing& Input;
    bool Cancel{};
    explicit FCrossProbe(const FCrossing& Source) : Input(Source) {}

    std::string_view GetName() const noexcept override { return "ParticleDraw.CheckCrossing"; }
    std::int32_t GetOrder() const noexcept override { return 500; }
    bool OnAttach(const FRenderContext& C) override
    {
        std::string Error;
        Shader=C.ShaderCompiler->Compile<FCrossRead>(Error);
        Require(bool(Shader),Error);
        for (auto& B : Hosts)
        {
            B=C.RHI->CreateBuffer(Desc);
            if (!B.IsValid()) { OnDetach(C); return false; }
        }
        return true;
    }
    void OnDetach(const FRenderContext& C) noexcept override
    {
        for (auto B : Hosts) if (B.IsValid()) C.RHI->DestroyBuffer(B);
        Hosts={};
    }
    void OnDeviceFault() noexcept override { Hosts={}; }
    void OnRecord(const FRenderFrameContext& C) override
    {
        const auto* Main=C.Blackboard->Find<FOutput>();
        const auto* Back=C.Blackboard->Find<FCaptureOutputs>();
        const auto* V=C.Blackboard->Find<FRenderViews>();
        if (!V || V->Captures.size()!=1 || !Main || !Back || Back->Views.size()!=1) return C.RequestAbort();
        auto& G=C.Builder;
        const auto Temp=G.CreateTransientBuffer({Desc.SizeBytes,ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,
            ERHIMemoryUsage::GpuOnly,"ParticleDraw.Result"});
        const FCrossRead::FParameters Data{V->Main.SceneColor.Texture,V->Captures[0].SceneColor.Texture,
            Main->TranslucentCount,Back->Views[0].TranslucentCount,Temp};
        if (!G.AddPass("ParticleDraw.Compare",C.Pipelines.GetOrCreateComputePipeline(Shader),Data,Dispatch2D({Side,Side}))
            || !ComputeRDG::RecordReadback(G,Temp,Hosts.at(Input.Tick-1),Desc) || Cancel) C.RequestAbort();
    }

    void Check(IRHI& Device) const
    {
        std::vector<U> Data(Size);
        for (U Tick=1; Tick<=Hosts.size(); ++Tick)
        {
            Require(Device.ReadbackBuffer(Hosts[Tick-1],std::as_writable_bytes(std::span(Data))),"crossing readback");
            for (U View=0; View<2; ++View)
            {
                const bool Empty=Tick==3 || (Tick==5 && View==1);
                const U Live=Empty ? 0 : Tick==4 ? (CrossingCount+4)/5 : CrossingCount;
                Require(Data[2*Pixels+View]==Live,"transparent visibility count");
                for (U Tile=0; Tile<Bank; ++Tile)
                {
                    std::vector<std::pair<float,U>> Order;
                    for (U I=Tile; I<CrossingCount; I+=Bank)
                    {
                        if (Empty || (Tick==4 && I%5)) continue;
                        float Z=I==2*Bank ? .875f : Tile%3==0 ? .5f : ((I<Bank)==(Tile%2==0) ? .75f : .25f);
                        if (Tick==2) Z=1-Z;
                        Order.emplace_back(View ? 1-Z : Z,I);
                    }
                    std::ranges::sort(Order);
                    std::array<float,3> RGB{};
                    for (auto [Z,I] : Order)
                    {
                        for (auto& V : RGB) V*=.5f;
                        RGB[I/Bank]+=.5f;
                    }
                    for (U Y=0; Y<8; ++Y)
                    for (U X=0; X<4; ++X)
                    {
                        const U I=(8*(Tile/32)+Y)*Side+4*(Tile%32)+X;
                        const U Color=Data[2*I+View];
                        for (U K=0; K<3; ++K)
                        {
                            if (std::abs(float((Color>>(8*K))&255u)-RGB[K]*255)<=1) continue;
                            std::fprintf(stderr,"crossing tick=%u view=%u tile=%u pixel=%u actual=%08x expected=(%g,%g,%g)\n",
                                Tick,View,Tile,I,Color,RGB[0],RGB[1],RGB[2]);
                            throw std::runtime_error("stale transparent order");
                        }
                    }
                }
            }
        }
    }
};
} // namespace ParticleDraw
