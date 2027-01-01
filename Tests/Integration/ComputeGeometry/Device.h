// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "Inspect.h"
#include <ComputeRendering/DeviceObjects.h>
#include <GPUDriven/InstanceData.h>
#include <algorithm>
#include <optional>

namespace GeometryCases
{
namespace Columns=ComputeParticlesRDG;

// The device owns position, velocity and packed surface data. No per-step
// position, time, colour, coverage or transform arrives from the host.
struct FIntegrateCS
{
    static constexpr FShaderGroupSize GroupSize{8,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Previous)
        MAHO_WRITE_BUFFER(Next)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i>=2u) return;
    vec2 prior=uintBitsToFloat(uvec2(Previous[2u*i],Previous[2u*i+1u]));
    float x=prior.x+prior.y;
    Next[2u*i]=floatBitsToUint(x);
    Next[2u*i+1u]=floatBitsToUint(-prior.y);
    vec4 tint=x>0. ? vec4(0,1,0,.75) : prior.y>0. ? vec4(0,0,1,.5) : vec4(1,0,0,.25);
    Next[4u+i]=packUnorm4x8(tint);
}
)glsl";
};

struct FProjectCS
{
    static constexpr FShaderGroupSize GroupSize{8,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Columns)
        MAHO_READ_BUFFER(Original)
        MAHO_WRITE_BUFFER(Objects)
        MAHO_SHADER_VALUE(std::uint32_t, First)
        MAHO_SHADER_VALUE(std::uint32_t, Count)
        MAHO_SHADER_VALUE(std::uint32_t, MotionOffset)
        MAHO_SHADER_VALUE(std::uint32_t, SurfaceOffset)
    MAHO_END_SHADER_PARAMETERS()
    static bool BindColumns(const Columns::FDeviceView& View,FParameters& Params)
    {
        const auto Motion=View.Column(0), Surface=View.Column(1);
        if (!Motion || Motion->Stride!=2 || !Surface || Surface->Stride!=1) return false;
        Params.MotionOffset=Motion->Offset;
        Params.SurfaceOffset=Surface->Offset;
        return true;
    }
    static inline const std::string Source=std::string("#version 460\n#include <Maho/Parameters.glsl>\n")
        +std::string(FRigidInstanceWord::Shader)+R"glsl(
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i>=Params.Count) return;
    uint k=Params.MotionOffset+2u*i;
    vec2 motion=uintBitsToFloat(uvec2(Columns[k],Columns[k+1u]));
    mat4 m=mat4(.25,0,0,0, 0,.375,0,0, 0,0,1,0, motion.x,0,.75,1);
    uint src=36u*(Params.First+i), dst=36u*i;
    for (uint j=0u;j<16u;++j) {
        float value=m[j/4u][j%4u];
        Objects[dst+j]=floatBitsToUint(value);
        Objects[dst+16u+j]=floatBitsToUint(j==12u ? value+motion.y : value);
    }
    Objects[dst+32u]=Original[src+32u];
    StoreInstanceWord(Objects,i,Columns[Params.SurfaceOffset+i]);
    Objects[dst+34u]=Original[src+34u];
    Objects[dst+35u]=Original[src+35u];
}
)glsl";
};

MAHO_BEGIN_SHADER_PARAMETERS(FMutatingProjection)
    MAHO_READ_WRITE_BUFFER(Columns)
    MAHO_READ_BUFFER(Original)
    MAHO_WRITE_BUFFER(Objects)
    MAHO_SHADER_VALUE(std::uint32_t, First)
    MAHO_SHADER_VALUE(std::uint32_t, Count)
MAHO_END_SHADER_PARAMETERS()
static_assert(ComputeRendering::HasDeviceObjectBindings<FProjectCS::FParameters>());
static_assert(!ComputeRendering::HasDeviceObjectBindings<FMutatingProjection>());

enum class EDeviceCase { Off, Run, Compact, Cancel, Stale, Unwritten, BadLayout, Short };

struct FSimulation final : IRenderFeature
{
    using FInput=TComputePipeline<FIntegrateCS>;
    using FDeviceView=Columns::FDeviceView;
    using FOperation=ComputeRendering::TDeviceObjects<FProjectCS>;
    static constexpr std::array Initial{-.375f,-.125f,.625f,-.125f,0.f,0.f};
    static constexpr FRHIBufferDesc Desc{sizeof(Initial),ERHIBufferUsage::Storage,
        ERHIMemoryUsage::GpuOnly,"GeometryCases.Resident"};
    const Columns::FLayout Layout{2,std::array{2u,1u}};
    Compute::FGraph Plan;
    static constexpr auto Integrate=[](const Columns::FStep& Step,const FInput& Pipeline)
    {
        return Step.Dispatch<FIntegrateCS>("GeometryCases.Integrate",Pipeline,
            {Step.Previous.Buffer(),Step.Candidate.Buffer()});
    };
    Compute::TResourceRef<Columns::FRecording> Recording=Plan.Input<Columns::FRecording>("Recording");
    Compute::TResourceRef<FInput> Input=Plan.Input<FInput>("Pipeline");
    Compute::TResourceRef<FDeviceView> Result=Columns::AddKernel(Plan,"Step",Recording,Input,Integrate);
    std::array<FRHIBufferHandle,2> Resident{};
    std::optional<ComputeRDG::FBufferState> State;
    TCompiledShader<FIntegrateCS> Integrator;
    TCompiledShader<FProjectCS> Projector;
    EDeviceCase Trial=EDeviceCase::Off;
    // Kept solely for a deliberate cross-graph rejection.
    std::shared_ptr<const FDeviceView> Stale;
    struct FList
    {
        static constexpr bool bDeclarationOnly=true;
        std::array<const IGeometryOperation*,1> Items;
    };

    std::string_view GetName() const noexcept override { return "GeometryCases.Simulation"; }
    std::int32_t GetOrder() const noexcept override { return -1; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        std::string Error;
        Require(Plan.Compile(Error),Error);
        Integrator=Ctx.ShaderCompiler->Compile<FIntegrateCS>(Error);
        Require(bool(Integrator),Error);
        Projector=Ctx.ShaderCompiler->Compile<FProjectCS>(Error);
        Require(bool(Projector),Error);
        for (auto& Handle : Resident)
        {
            Handle=Ctx.RHI->CreateBuffer(Desc);
            if (!Handle.IsValid())
            {
                OnDetach(Ctx);
                return false;
            }
        }
        State.emplace(Resident,Desc);
        return true;
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        for (auto Handle : Resident)
            if (Handle.IsValid()) Ctx.RHI->DestroyBuffer(Handle);
        OnDeviceFault();
    }
    void OnDeviceFault() noexcept override
    {
        Stale.reset();
        State.reset();
        Resident={};
    }
    void OnRecord(const FRenderFrameContext& C) override
    {
        if (Trial==EDeviceCase::Off) return;
        auto& Graph=C.Builder;
        const auto From=State->Step();
        const auto Seed=From ? std::span<const std::byte>{} : std::as_bytes(std::span(Initial));
        std::shared_ptr<const FDeviceView> Data;
        const auto Advance=[&](const ComputeRDG::FBufferStep& Step)
        {
            Compute::FInstance Local;
            Compute::FRun Run(Plan,Local);
            const auto Id=Graph.GetGraphId();
            if (!Run.Bind(Recording,Id,Columns::FRecording{Graph,C.Caps->Raw,Step,Layout})
                || !Run.Bind(Input,Id,C.Pipelines.GetOrCreateComputePipeline(Integrator))
                || !Run.Require(Result) || !Run.Execute() || Run.Stats().Executed!=1) return false;
            Data=Run.Get<FDeviceView>(Result);
            if (!Data || !Data->BelongsTo(Graph) || Data->Buffer()!=Step.Candidate) return false;
            if (Trial==EDeviceCase::Stale) Data=std::exchange(Stale,{});
            else if (Trial==EDeviceCase::Unwritten || Trial==EDeviceCase::BadLayout || Trial==EDeviceCase::Short)
            {
                const auto Shape=Trial==EDeviceCase::BadLayout ? Columns::FLayout(2,std::array{3u}) : Layout;
                const auto Handle=Trial==EDeviceCase::Unwritten ? Step.Previous : Step.Candidate;
                Data=std::make_shared<FDeviceView>(FDeviceView::Open(Graph,C.Caps->Raw,Handle,Shape,
                    {0,Trial==EDeviceCase::Short ? 1u : 2u}));
                if (!Data->BelongsTo(Graph)) return false;
            }
            else if (!From && Trial==EDeviceCase::Run) Stale=Data;
            return Data && (Trial!=EDeviceCase::Stale || !Data->BelongsTo(Graph));
        };
        if (!State->RecordRDG(Graph,From,From+1,Seed,Advance).IsValid()) return C.RequestAbort();
        const auto Range=Trial==EDeviceCase::Compact ? FGeometryRowRange{2,2} : FGeometryRowRange{};
        auto& Op=C.Blackboard->Emplace<FOperation>(std::move(Data),
            C.Pipelines.GetOrCreateComputePipeline(Projector),Range);
        auto& Ops=C.Blackboard->Emplace<FList>(FList{{&Op}});
        C.Blackboard->Find<FView>()->Operations=Ops.Items;
    }
};

void CheckDeviceGraph(IRDGService& Service,std::uint64_t Graph)
{
    FRDGGraphInspectSnapshot Snapshot{};
    Require(Service.GetLastCompiledGraphSnapshot(Snapshot) && Snapshot.GraphId==Graph,"device graph");
    const auto Pass=[&](std::string_view Name)->const FRDGPassInspectInfo&
    {
        const auto Match=[&](const auto& P){return P.bAlive && P.Name==Name;};
        Require(std::ranges::count_if(Snapshot.Passes,Match)==1,"device pass "+std::string(Name));
        return *std::ranges::find_if(Snapshot.Passes,Match);
    };
    const auto& Sim=Pass("GeometryCases.Integrate");
    const auto& Geometry=Pass("Compute.DeviceObjects");
    Require(Sim.ExecOrder<Geometry.ExecOrder
        && std::ranges::find(Geometry.Dependencies,Sim.DeclaredIndex)!=Geometry.Dependencies.end()
        && std::ranges::find(Geometry.ReadResources,"Compute.Candidate")!=Geometry.ReadResources.end(),
        "missing simulation to geometry device dependency");
}
} // namespace GeometryCases
