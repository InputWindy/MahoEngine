// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GPUDriven/GeometryRenderFeature.h>
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>
#include <TranslucencyRenderFeature/TranslucencyRenderFeature.h>
#include "../RenderTestPolicies.h"
#include "ParticleScene.h"
#include "Crossing.h"
#include "OrderScale.h"

#include <chrono>
#include <thread>

namespace ParticleDraw
{
struct FPolicy : RenderTests::FOfflineDriven
{
    static constexpr bool bRequireBindless=true, bRequireMultiDrawIndirect=true;
};
using FRenderer=TRenderFramework<FPolicy>;
using FBase=TGeometryRenderFeature<TGeometryTraits<Translucency::FAlphaTraits,true,true>>;
using FSelect=TVisibilityRenderFeature<TVisibilityTraits<false,false,false>>;
using FRaster=TMaterialResolveRenderFeature<FBase,FSelect>;
using FBlend=Translucency::TRenderFeature<Translucency::FAlphaTraits>;
static_assert(FRenderer::SupportsPipeline<FBase,FSelect,FRaster,FBlend>());

struct FRead
{
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Radiance, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(Depth, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(Top, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(Shadow, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(Motion, NearestClamp)
        MAHO_READ_BUFFER(Counts)
        MAHO_WRITE_BUFFER(Words)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    ivec2 q=ivec2(gl_GlobalInvocationID.xy);
    ivec2 n=textureSize(Radiance,0);
    if (any(greaterThanEqual(q,n))) return;
    int i=8*(q.y*n.x+q.x);
    Words[i]=packUnorm4x8(texelFetch(Radiance,q,0));
    Words[i+1]=floatBitsToUint(texelFetch(Depth,q,0).r);
    Words[i+2]=floatBitsToUint(texelFetch(Top,q,0).r);
    Words[i+3]=floatBitsToUint(texelFetch(Shadow,q,0).r);
    vec4 velocity=texelFetch(Motion,q,0);
    for (int k=0;k<4;++k) Words[i+4+k]=floatBitsToUint(velocity[k]);
    if (i==0) Words[8*n.x*n.y]=Counts[0];
}
)glsl";
};

struct FProbe final : IRenderFeature
{
    static constexpr U Size=Pixels*8+1;
    static constexpr FRHIBufferDesc Desc{Size*sizeof(U),ERHIBufferUsage::TransferDst,
        ERHIMemoryUsage::GpuToCpu,"ParticleDraw.Checks"};
    TCompiledShader<FRead> Shader;
    std::array<FRHIBufferHandle,Events.size()> Hosts{};
    const FProducer& Source;
    EMode Mode{};
    bool Cancel{};
    explicit FProbe(const FProducer& Producer) : Source(Producer) {}

    std::string_view GetName() const noexcept override { return "ParticleDraw.Inspect"; }
    std::int32_t GetOrder() const noexcept override { return 500; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        std::string Error;
        Shader=Ctx.ShaderCompiler->Compile<FRead>(Error);
        Require(bool(Shader),Error);
        for (auto& Handle : Hosts)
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
        for (auto Handle : Hosts) if (Handle.IsValid()) Ctx.RHI->DestroyBuffer(Handle);
        Hosts={};
    }
    void OnDeviceFault() noexcept override { Hosts={}; }
    void OnRecord(const FRenderFrameContext& C) override
    {
        const auto* Stats=C.Blackboard->Find<FOutput>();
        const auto* V=C.Blackboard->Find<FRenderViews>();
        const bool Alpha=Mode==EMode::Translucent;
        if (!V || V->Captures.size()!=2 || !V->Captures[0].bDepthOnly || !V->Captures[1].bDepthOnly
            || !Stats || Stats->Visibility.Ids.IsValid()!=Source.Resolve
            || Stats->TranslucentCount.IsValid()!=Alpha
            || Stats->Uploads.GeneratedBytes!=Capacity*(sizeof(FVertexObjectData)+sizeof(FCandidate))) return C.RequestAbort();
        auto& G=C.Builder;
        const auto Temp=G.CreateTransientBuffer({Desc.SizeBytes,ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,
            ERHIMemoryUsage::GpuOnly,"ParticleDraw.Pixels"});
        const FRead::FParameters Data{V->Main.SceneColor.Texture,V->Main.SceneDepth.Texture,
            V->Captures[0].SceneDepth.Texture,V->Captures[1].SceneDepth.Texture,V->Main.Velocity.Texture,
            Alpha ? Stats->TranslucentCount : Stats->Counts,Temp};
        if (!G.AddPass("ParticleDraw.Sample",C.Pipelines.GetOrCreateComputePipeline(Shader),Data,Dispatch2D({Side,Side}))
            || !ComputeRDG::RecordReadback(G,Temp,Hosts.at(Source.Tick-1),Desc) || Cancel) C.RequestAbort();
    }

    // Executed only after the complete sequence has been submitted.
    void Check(IRHI& Device) const
    {
        struct FCell
        {
            ComputeParticles::FIdentity Id{};
            int Y{};
        };
        std::array<FCell,Capacity> Prior{};
        Sim::FState Reference;
        std::vector<U> Words(Size);
        for (U T=1; T<=Events.size(); ++T)
        {
            Reference=Sim::Advance(Reference,T,Sim::MakeBatch(T,Events[T-1]));
            const auto& Rows=Reference.Rows();
            std::array<FCell,Capacity> Now{};
            for (std::size_t I=0; I<Rows.Size(); ++I)
            {
                const auto [Lane,Y,V,Hits]=Rows.Read(I);
                Require(Lane<Capacity && !Now[Lane].Id.Step,"duplicate logical lane");
                Now[Lane]={Rows.Keys()[I],5+int(std::floor(Y*2))};
                Require(Now[Lane].Y>=3 && Now[Lane].Y<=13,"particle escaped published bounds");
            }
            Require(Device.ReadbackBuffer(Hosts[T-1],std::as_writable_bytes(std::span(Words))),"pixel readback");
            if (Words.back()!=Rows.Size())
                throw std::runtime_error("draw count mode="+std::to_string(unsigned(Mode))+" tick="+std::to_string(T)
                    +" wanted="+std::to_string(Rows.Size())+" actual="+std::to_string(Words.back()));
            if (T==4 || T==5 || T==16) Require(Words.back()==Capacity,"full");
            if (T==11 || T==12) Require(Words.back()==(T==11?0u:4u),"drain or respawn");

            for (U I=0; I<Pixels; ++I)
            {
                const U X=I%Side, Y=I/Side, Lane=(Y/16)*8+X/16;
                const auto& Cell=Now[Lane];
                const auto Id=Cell.Id;
                const int Left=Mode==EMode::Opaque ? 4 : Id.Ordinal ? 10 : 6;
                const auto Coverage=[&](int Offset)
                {
                    const int Ux=int(X%16)-Offset;
                    return Id.Step && Ux>=Left && Ux<12 && int(Y%16)>=Cell.Y-3 && int(Y%16)<Cell.Y+3;
                };
                const bool Lit=Coverage(0), Opaque=Mode!=EMode::Translucent;
                const bool Solid=Lit && Opaque, Cast=Coverage(2) && Opaque;
                const auto* P=Words.data()+8*I;
                // Masked instance coverage rejects sample history (W only).
                // A surviving occupant still has geometric motion in XYZ.
                const bool Continuous=Solid && T!=6 && Id==Prior[Lane].Id;
                const bool Retained=Continuous && Mode==EMode::Opaque;
                const auto Equal=[&](U K,float F){return std::abs(std::bit_cast<float>(P[K])-F)<.0001f;};
                bool OK=Equal(1,Solid?.625f:0.f) && Equal(2,Solid?.625f:0.f) && Equal(3,Cast?.375f:1.f)
                    && Equal(4,0) && Equal(5,Continuous ? float(Prior[Lane].Y-Cell.Y)/Side : 0)
                    && Equal(6,Continuous?.625f:0.f) && Equal(7,!Solid?0.f:Retained?1.f:-1.f);
                const std::array<U,4> RGBA{U(Id.Step*13)&255u,U(Id.Sequence)&255u,
                    Id.Generation*38+Id.Ordinal*121,255};
                for (U K=0; K<4; ++K)
                {
                    const int Byte=int((P[0]>>(8*K))&255u);
                    OK&=std::abs(Byte-(Lit ? int(RGBA[K])/(Opaque?1:2) : 0))<=1;
                }
                if (!OK)
                {
                    std::fprintf(stderr,"mode=%u tick=%u xy=%u,%u lane=%u born=%u lit=%d cast=%d history=%d "
                        "rgba=%08x z=%g,%g,%g motion=%g,%g,%g,%g\n",unsigned(Mode),T,X,Y,Lane,U(Id.Step),
                        int(Lit),int(Cast),int(Retained),P[0],std::bit_cast<float>(P[1]),std::bit_cast<float>(P[2]),
                        std::bit_cast<float>(P[3]),std::bit_cast<float>(P[4]),std::bit_cast<float>(P[5]),
                        std::bit_cast<float>(P[6]),std::bit_cast<float>(P[7]));
                    throw std::runtime_error("unexpected particle pixel");
                }
            }
            Prior=Now;
        }
    }
};

void CheckGraph(IRDGService& Service,std::uint64_t Graph,std::string_view Simulation,U Orders,U Merges)
{
    FRDGGraphInspectSnapshot Snapshot{};
    Require(Service.GetLastCompiledGraphSnapshot(Snapshot) && Snapshot.GraphId==Graph,"graph inspection");
    const auto Pass=[&](std::string_view Name)->const FRDGPassInspectInfo&
    {
        const auto Match=[&](const auto& P){return P.bAlive && P.Name==Name;};
        Require(std::ranges::count_if(Snapshot.Passes,Match)==1,"pass "+std::string(Name));
        return *std::ranges::find_if(Snapshot.Passes,Match);
    };
    const auto& Simulate=Pass(Simulation);
    const auto& Project=Pass("Compute.ParticleDraws");
    const auto& Ready=Simulation=="ParticleDraw.Advance" ? Pass("ParticleDraw.Bounds") : Project;
    Require(Simulate.ExecOrder<Project.ExecOrder
        && std::ranges::find(Project.Dependencies,Simulate.DeclaredIndex)!=Project.Dependencies.end()
        && std::ranges::find(Project.ReadResources,"Compute.Candidate")!=Project.ReadResources.end(),
        "missing same-graph particle dependency");
    U Local=0, Merge=0;
    for (const auto& P : Snapshot.Passes)
    {
        if (!P.bAlive) continue;
        if (P.Name=="Compute.OrderDepth")
        {
            Require(Ready.ExecOrder<P.ExecOrder,"sorting before the instance update");
            ++Local;
        }
        if (P.Name=="Compute.MergeDepth") ++Merge;
    }
    Require(Local==Orders && Merge==Merges,"unexpected number of depth ordering passes");
}

struct FTest final : FEngineBase
{
    void CheckCrossings(FRenderer& Renderer,IRHI& Device,FCrossing& Crossing,FCrossProbe& Colors,FBlend& Blend)
    {
        Require(Renderer.AttachExternalFeature(&Crossing) && Renderer.AttachExternalFeature(&Colors),"crossing features");
        auto& Tasks=TaskSystem();
        const auto Before=Device.GetCounters();
        for (U Tick=1; Tick<=Colors.Hosts.size(); ++Tick)
        {
            Crossing.Tick=Tick;
            Crossing.CPUCapture=Tick==1;
            Crossing.Omit=Tick==2;
            Colors.Cancel=Tick==2;
            // Input IDs, output IDs, and two key buffers per colour view.
            constexpr std::uint64_t Bytes=2*CrossingCount*(4+4+8+8);
            std::array Limits{FRenderAllocation{.Feature=&Blend,.Bytes=Bytes-(Tick==3)}};
            for (;;)
            {
                const auto Number=Tasks.Frame()+1;
                Require(Tasks.Advance(Number).Frame==Number,"crossing clock");
                const auto Submitted=Renderer.RenderFrame(Tasks,{.Budget={.Allocations=Limits}});
                if (Crossing.CPUCapture || Limits[0].Bytes<Bytes)
                {
                    Require(!Submitted && (Crossing.CPUCapture
                            ? Renderer.GetLastError().ends_with("Geometry.GPUResident") : Limits[0].Usage.Rejected)
                        && Crossing.State->Poll()==ComputeRDG::EPublication::Cancelled
                        && Crossing.State->Step()==Tick-1,"CPU order or too-small sort budget was accepted");
                    Crossing.CPUCapture=false;
                    Limits[0].Bytes=Bytes;
                    continue;
                }
                if (Crossing.Omit)
                {
                    Require(Crossing.Bad.Called && !Submitted
                        && Renderer.GetLastError().ends_with(Translucency::FAlphaTraits::Name)
                        && Crossing.State->Poll()==ComputeRDG::EPublication::Cancelled
                        && Crossing.State->Step()==Tick-1,"missing order was not rejected");
                    Crossing.Omit=false;
                    continue;
                }
                if (Colors.Cancel)
                {
                    Require(!Submitted && Renderer.GetLastError().ends_with(Colors.GetName())
                        && Crossing.State->Poll()==ComputeRDG::EPublication::Cancelled
                        && Crossing.State->Step()==Tick-1,"crossing cancellation");
                    Colors.Cancel=false;
                    continue;
                }
                if (!Submitted) throw std::runtime_error("crossing "+std::string(Renderer.GetLastError()));
                Require(Renderer.WaitForSubmissions() && Submitted.GetStatus()==ERDGSubmitStatus::Accepted
                    && Submitted.GetSubmitResult().Presentation==ERHIPresentationResult::NotRequested
                    && Crossing.State->Poll()==ComputeRDG::EPublication::Accepted
                    && Crossing.State->Step()==Tick,"crossing submission");
                const U Views=Tick==5 ? 1 : 2;
                Require(Limits[0].Usage.Bytes==Bytes-(2-Views)*16*CrossingCount,"sort byte accounting");
                CheckGraph(*Renderer.GetRDG(),Submitted.GraphId,"ParticleDraw.Advance",Views,5*Views);
                break;
            }
        }
        Require(Device.GetCounters().Readbacks==Before.Readbacks && Device.WaitIdle(),"crossing readback order");
        Colors.Check(Device);
        Require(Renderer.DetachExternalFeature(&Colors) && Renderer.DetachExternalFeature(&Crossing),"retire crossing");
        std::printf("PASS transparent crossing candidates=%u views=2 frames=5 pixels=%u cancelled=4\n",CrossingCount,10*Pixels);
    }

    int OnRun() override try
    {
        FProducer Producer;
        FProbe Probe(Producer);
        FCrossing Crossing;
        FCrossProbe Colors(Crossing);
        FOrderScale Scale;
        std::optional<FBase> Geometry;
        FSelect Select;
        FRaster Raster;
        FBlend Blend;
        FRenderer Renderer;
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent={Side,Side};
        Desc.FramesInFlight=2;
        Desc.DebugName="ComputeParticleDraw";
        if (!Renderer.Initialize(WorkerPool(),std::move(Desc))) throw std::runtime_error(std::string(Renderer.GetLastError()));
        auto Device=GetRHI();
        Require(Device && !Device->HasPresentationSurface(),"headless only");
        auto& Tasks=TaskSystem();
        Scale.Run(Renderer,*Device,Tasks);
        Require(Renderer.AttachExternalFeature(&Producer) && Renderer.AttachExternalFeature(&Select)
            && Renderer.AttachExternalFeature(&Raster) && Renderer.AttachExternalFeature(&Blend)
            && Renderer.AttachExternalFeature(&Probe),"attach render stages");
        U Frames=0, Cancelled=0;
        for (auto Mode : {EMode::Opaque,EMode::Masked,EMode::Translucent})
        {
            Geometry.emplace(std::vector<FSurface>{Program(Mode)});
            if (!Renderer.AttachExternalFeature(&*Geometry)) throw std::runtime_error(std::string(Geometry->GetAttachError()));
            const auto End=std::chrono::steady_clock::now()+std::chrono::seconds(35);
            FMaterialCompileDiagnostic Diag;
            while (Geometry->GetProgramState(&Diag)==EMaterialPermutationState::Pending)
            {
                Require(std::chrono::steady_clock::now()<End,"shader timeout");
                Renderer.GetMaterial()->PumpAsyncCompilations();
                std::this_thread::yield();
            }
            Require(Geometry->IsReady(),Diag.Message+"\n"+Diag.RawCompilerLog);
            Producer.Reset(Mode!=EMode::Opaque);
            Probe.Mode=Mode;
            const auto Before=Device->GetCounters();
            for (U T=1; T<=Events.size(); ++T)
            {
                Producer.Tick=T;
                Producer.Resolve=Mode==EMode::Opaque && T%2==0;
                Producer.DeviceOrder=Mode==EMode::Translucent && T%2==0;
                Probe.Cancel=T==5 || T==11 || T==12;
                for (;;)
                {
                    const auto Number=Tasks.Frame()+1;
                    Require(Tasks.Advance(Number).Frame==Number,"frame clock");
                    const auto Submitted=Renderer.RenderFrame(Tasks);
                    auto& State=*Producer.State;
                    if (Probe.Cancel)
                    {
                        Require(!Submitted && Renderer.GetLastError().ends_with(Probe.GetName())
                            && State.Poll()==ComputeRDG::EPublication::Cancelled && State.Step()==T-1,"late cancellation");
                        Probe.Cancel=false;
                        ++Cancelled;
                        continue;
                    }
                    if (!Submitted) throw std::runtime_error("record tick "+std::to_string(T)
                        +" "+std::string(Renderer.GetLastError()));
                    Require(Renderer.WaitForSubmissions() && Submitted.GetStatus()==ERDGSubmitStatus::Accepted
                        && Submitted.GetSubmitResult().Presentation==ERHIPresentationResult::NotRequested
                        && State.Poll()==ComputeRDG::EPublication::Accepted && State.Step()==T,"submit");
                    Producer.Prior=Submitted.GraphId;
                    CheckGraph(*Renderer.GetRDG(),Submitted.GraphId,"Particle.Integrate",U(Producer.DeviceOrder),0);
                    ++Frames;
                    break;
                }
            }
            Require(Device->GetCounters().Readbacks==Before.Readbacks,"readback before final submission");
            Require(Device->WaitIdle(),"wait for test pixels");
            Probe.Check(*Device);
            if (Mode==EMode::Translucent)
            {
                Require(Renderer.DetachExternalFeature(&Probe) && Renderer.DetachExternalFeature(&Producer),
                    "retire particle pair");
                CheckCrossings(Renderer,*Device,Crossing,Colors,Blend);
            }
            Require(Renderer.DetachExternalFeature(&*Geometry) && Geometry->WasReleased(),"retire geometry");
        }
        Require(!Device->GetCounters().ValidationErrors,"GPU validation");
        Renderer.Shutdown();
        std::printf("PASS ComputeParticleDraw frames=%u cancelled=%u modes=3 capacity=%u samples=%u "
            "simulationReadbacks=0 validation=0\n",Frames,Cancelled,Capacity,Frames*Pixels);
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr,"ComputeParticleDraw failed: %s\n",Error.what());
        return 1;
    }
};
} // namespace ParticleDraw
MAHO_IMPLEMENT_ENGINE(::ParticleDraw::FTest)
