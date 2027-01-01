// Copyright (c) 2026 Maho Engine contributors.
#include "Fixture.h"

#include <algorithm>
#include <bit>
#include <stdexcept>
#include <cmath>
#include <limits>
#include <utility>

namespace Maho::ParticleTest
{
std::vector<FEvent> MakeBatch(U Step,U Count)
{
    std::vector<FEvent> Batch;
    for (U I=0; I<Count; ++I)
    {
        const auto Lane=(((Step-1)%Life)*EventLimit+I)*Births;
        Batch.push_back({Step,Step*100+I+1,Lane,0.25f*(I%4),-0.25f*(I+1)});
    }
    std::reverse(Batch.begin(),Batch.end());
    if (!Batch.empty()) Batch.push_back(Batch.front());
    return Batch;
}

// This reference never indexes resident storage. Only the comparison knows the permutation.
FState Advance(const FState& Prior,U Step,std::span<const FEvent> Batch)
{
    const auto Spawn=[](const FEvent& E,FIdentity Id,FData::FRow& Row)
    {
        Row={E.Lane+Id.Ordinal,E.Height,E.Velocity+float(Id.Ordinal)*0.25f,0u};
        return true;
    };
    const auto Update=[](FIdentity,FData::FRow& Row,const auto&)
    {
        auto& [Lane,Y,V,Hits]=Row;
        V-=0.25f;
        Y+=V;
        if (Y<0.0f) { Y=-Y; V*=-0.5f; ++Hits; }
        return EResponse::Keep;
    };
    FState Result;
    if (!Prior.Advance(StepRules,Step,Batch,Spawn,Update,Result)) throw std::runtime_error("CPU particle step");
    return Result;
}

// Each lane owns one destination slot. The storage permutation changes on every step,
// so identity and lifetime must travel with the contents of the previous slot.
const std::string_view FMove::Source=R"glsl(#version 450
#include <Maho/Parameters.glsl>
uint place(uint lane,uint tick,uint n) { return (lane+(tick%n)*17u)%n; }
void main()
{
    uint lane=gl_GlobalInvocationID.x;
    uint n=Params.Capacity;
    if (lane>=n) return;
    uint src=place(lane,Params.Now-1u,n);
    uint dst=place(lane,Params.Now,n);
    uint born=Prior[src];
    uint serial=Prior[n+src], ordinal=Prior[2u*n+src], epoch=Prior[3u*n+src];
    precise float y=uintBitsToFloat(Prior[5u*n+src]);
    precise float v=uintBitsToFloat(Prior[6u*n+src]);
    uint contacts=Prior[7u*n+src];
    if (born!=0u && Params.Now-born>=Params.Lifetime) born=0u;
    if (born!=0u)
    {
        v-=0.25;
        y+=v;
        if (y<0.0) { y=-y; v=-0.5*v; ++contacts; }
    }
    uint stride=Params.EventStride;
    for (uint i=0u;i<Params.EventCount;++i)
    {
        uint first=Events[i];
        if (lane>=first && lane-first<Params.CountPerEvent)
        {
            born=Params.Now;
            serial=Events[stride+i];
            ordinal=lane-first;
            epoch=1u;
            y=uintBitsToFloat(Events[2u*stride+i]);
            v=uintBitsToFloat(Events[3u*stride+i])+float(ordinal)*0.25;
            contacts=0u;
        }
    }
    Next[dst]=born;
    Next[n+dst]=born==0u?0u:serial;
    Next[2u*n+dst]=born==0u?0u:ordinal;
    Next[3u*n+dst]=born==0u?0u:epoch;
    Next[4u*n+dst]=born==0u?0u:lane;
    Next[5u*n+dst]=born==0u?0u:floatBitsToUint(y);
    Next[6u*n+dst]=born==0u?0u:floatBitsToUint(v);
    Next[7u*n+dst]=born==0u?0u:contacts;
}
)glsl";

namespace
{
bool Upload(Compute::FContext& Context)
{
    const auto& R=Context.Read<FRecording>(0);
    const auto& In=Context.Read<FInputs>(1);
    if (!R.Graph || !R.State.To || R.State.To>std::numeric_limits<U>::max() ||
        In.Batch.size()>StepRules.Capacity/StepRules.MaxBirths) return false;
    for (const auto& E:In.Batch) if (E.Step!=R.State.To) return false;
    TEventHistory<FEvent> Unique;
    if (!Unique.Merge(StepRules,R.State.To,In.Batch)) return false;
    std::array<U,EventLimit*4> Staging{};
    std::array<bool,Slots> Claimed{};
    const auto Pool=(R.State.To-1)%Life*EventLimit*Births;
    U Index=0;
    for (const auto& E:Unique.Events())
    {
        if (E.Step!=R.State.To || E.Sequence>std::numeric_limits<U>::max() ||
            !std::isfinite(E.Height) || !std::isfinite(E.Velocity) ||
            E.Lane<Pool || E.Lane>Pool+EventLimit*Births-Births ||
            E.Lane%Births || Claimed[E.Lane] || Index>=EventLimit) return false;
        Claimed[E.Lane]=true;
        Staging[Index]=E.Lane;
        Staging[EventLimit+Index]=static_cast<U>(E.Sequence);
        Staging[2*EventLimit+Index]=std::bit_cast<U>(E.Height);
        Staging[3*EventLimit+Index]=std::bit_cast<U>(E.Velocity);
        ++Index;
    }
    const FLayout Layout(EventLimit,EventWidths);
    if (Layout.Bytes()>R.Caps.MaxStorageBufferRange) return false;
    const auto Handle=R.Graph.CreateTransientBuffer({Layout.Bytes(),ERHIBufferUsage::Storage,
        ERHIMemoryUsage::CpuToGpu,"Particle.Events"},std::as_bytes(std::span(Staging)));
    auto View=FDeviceView::Open(R.Graph,R.Caps,Handle,Layout,{0,Index});
    return View.BelongsTo(R.Graph) && Context.Write(FDeviceInputs{In.Pipeline,std::move(View)});
}

bool Integrate(const FStep& S,const FDeviceInputs& Input)
{
    const auto& Source=Input.Events;
    if (!Source.BelongsTo(S.Graph) || Source.Range().First || Source.Layout().Columns()!=4 ||
        S.Candidate.Layout().Columns()!=Fields || S.Candidate.Range().Count!=Slots ||
        S.To>std::numeric_limits<U>::max()) return false;
    for (std::size_t I=0; I<Fields; ++I)
        if (S.Candidate.Column(I)->Stride!=1) return false;
    const FMove::FParameters Args{S.Previous.Buffer(),Source.Buffer(),S.Candidate.Buffer(),
        S.Candidate.Range().Count,static_cast<U>(S.To),Source.Range().Count,Source.Layout().Capacity(),
        Life,Births};
    return S.Dispatch<FMove>("Particle.Integrate",Input.Pipeline,Args);
}
}

FPlan::FPlan()
    : EventView(Graph.Add<FDeviceInputs>("Particle.Batch",{Device,Input},Upload,1,Compute::EPolicy::Transient))
    , Output(AddKernel(Graph,"Particle.Step",Device,EventView,Integrate))
{}

bool FPlan::Record(const FRecording& R,FInputs Inputs) const
{
    Compute::FInstance State;
    Compute::FRun Run(Graph,State);
    const auto Version=R.Graph.GetGraphId();
    if (!Run.Bind(Device,Version,R) || !Run.Bind(Input,Version,std::move(Inputs)) ||
        !Run.Require(Output) || !Run.Execute()) return false;
    const auto Result=Run.Get<FDeviceView>(Output);
    return Result && Result->BelongsTo(R.Graph) && Result->Buffer()==R.State.Candidate &&
        Run.Stats().Executed==2 && !Run.Stats().Reused;
}
} // namespace Maho::ParticleTest
