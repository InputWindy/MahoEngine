// Copyright (c) 2026 Maho Engine contributors.
#include "Fixture.h"
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <StreamingCore/Readback.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <thread>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::ParticleTest;
using namespace Maho::ComputeRDG;
using FRing=Streaming::FStreamingReadbackRing;
constexpr auto Bytes=sizeof(FWords);
constexpr FRHIBufferDesc ResidentDesc{Bytes,ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,
    ERHIMemoryUsage::GpuOnly,"Particle.Resident"};
constexpr FRHIBufferDesc DownloadDesc{Bytes,ERHIBufferUsage::TransferDst,
    ERHIMemoryUsage::GpuToCpu,"Particle.Result"};
#define CHECK(X) do { if (!(X)) throw std::runtime_error(#X); } while (false)

void CheckLayout()
{
    constexpr U Max=std::numeric_limits<U>::max();
    CHECK(!FLayout(0,Widths).Valid() && !FLayout(Max,Widths).Valid());
    CHECK(!FLayout(3,std::array<U,2>{1,0}).Valid() && !FLayout(1,{}).Valid());
    CHECK(!FLayout(2,std::array<U,2>{1,Max}).Valid());
    const FLayout Format(7,std::array<U,3>{1,4,2});
    CHECK(Format.Valid() && Format.Bytes()==196);
    const auto Slice=Format.Column(1,{3,2});
    CHECK(Slice && Slice->Offset==19 && Slice->Count==8 && Slice->Stride==4);
    const auto End=Format.Column(2,{7,0});
    CHECK(End && End->Offset==49 && !End->Count);
    CHECK(!Format.Column(3,{0,1}) && !Format.Column(1,{1,Max}) && !Format.Column(2,{Max,1}));
}

struct FRequest
{
    FRing::FTicket Ticket;
    FState Expected;
};

void Compare(FRing& Ring,const FRequest& Request)
{
    using E=FRing::EResult;
    FWords Actual{},Expected{};
    auto BytesOut=std::as_writable_bytes(std::span(Actual));
    const auto Deadline=std::chrono::steady_clock::now()+std::chrono::seconds(8);
    E Status;
    do
    {
        Status=Ring.Poll(Request.Ticket,BytesOut);
        if (Status==E::Pending) std::this_thread::yield();
    } while (Status==E::Pending && std::chrono::steady_clock::now()<Deadline);
    CHECK(Status==E::Ready && Ring.Poll(Request.Ticket,BytesOut)==E::Invalid);
    const auto& Rows=Request.Expected.Rows();
    const auto Tick=static_cast<U>(Request.Expected.Events().Now());
    for (std::size_t I=0; I<Rows.Size(); ++I)
    {
        const auto Key=Rows.Keys()[I];
        const auto [Lane,Y,V,Hits]=Rows.Read(I);
        CHECK(Lane<Slots);
        const auto Slot=(Lane+Tick*17)%Slots;
        CHECK(!Expected[Slot]);
        Expected[Slot]=static_cast<U>(Key.Step);
        Expected[Slots+Slot]=static_cast<U>(Key.Sequence);
        Expected[2*Slots+Slot]=Key.Ordinal;
        Expected[3*Slots+Slot]=Key.Generation;
        Expected[4*Slots+Slot]=Lane;
        Expected[5*Slots+Slot]=std::bit_cast<U>(Y);
        Expected[6*Slots+Slot]=std::bit_cast<U>(V);
        Expected[7*Slots+Slot]=Hits;
    }
    // Every input and coefficient is dyadic. Compare all words, including dead lanes.
    for (std::size_t I=0; I<Actual.size(); ++I)
        if (Actual[I]!=Expected[I])
        {
            std::fprintf(stderr,"step=%u field=%zu slot=%zu GPU=%u CPU=%u\n",
                Tick,I/Slots,I%Slots,Actual[I],Expected[I]);
            CHECK(false);
        }
}

class FGPUParticleCases final : public FEngineBase
{
    void Run(IRHI& Device,IRDGService& RDG,const TComputePipeline<FMove>& Pipeline,
             FBufferState& State,FRing& Ring)
    {
        CheckLayout();
        const FLayout Layout(Slots,Widths);
        FPlan Plan;
        std::string Error;
        CHECK(Plan.Graph.Compile(Error));
        auto& Tasks=TaskSystem();
        const FWords Initial{};
        FState Reference;
        FDeviceView Old;
        FTransition Pair;
        FRequest Prior;
        U Cancelled=0,Passes=0,Born=0,Retired=0,ContactRows=0;
        std::array<U,2> Uses{};
        for (U Step=1; Step<=11; ++Step)
        {
            const auto From=State.Step();
            CHECK(From==Step-1);
            const auto Batch=MakeBatch(Step,Step<=5?EventLimit:Step==6?5u:Step==7?3u:0u);
            auto Next=Advance(Reference,Step,Batch);
            const auto Seed=From?std::span<const std::byte>{}:std::as_bytes(std::span(Initial));
            const auto Reject=Step==2 || Step==5;
            auto Cancel=Step==1 || Step==5 || Step==9;
            bool BadBatch=Reject;
            for (;;)
            {
                FRDGBuilder Graph(RDG,{ERDGQueuePolicy::AllowAsyncCompute,false});
                CHECK(Graph && !Graph.GetPresentSource().IsValid());
                const auto Before=Device.GetCounters();
                const auto Record=[&](const FBufferStep& Binding)
                {
                    const FRecording R{Graph.View(),Device.GetCapabilities(),Binding,Layout};
                    CHECK(!Old.BelongsTo(R.Graph) && !Pair.BelongsTo(R.Graph));
                    auto Bad=R;
                    Bad.State.Candidate=Bad.State.Previous;
                    CHECK(!OpenStep(Bad));
                    Bad.State=Binding;
                    ++Bad.State.To;
                    CHECK(!OpenStep(Bad));
                    auto Limited=R.Caps;
                    Limited.MaxStorageBufferRange=Layout.Bytes()-1;
                    CHECK(!OpenStep({R.Graph,Limited,Binding,Layout}));
                    Limited=R.Caps;
                    Limited.MaxComputeWorkGroupCount[0]=1;
                    const auto TooWide=OpenStep({R.Graph,Limited,Binding,Layout});
                    CHECK(TooWide && !TooWide->Dispatch<FMove>("Particle.Limit",Pipeline,{}));
                    CHECK(!FDeviceView::Open(R.Graph,R.Caps,Binding.Candidate,Layout,{Slots,1}).Buffer().IsValid());
                    CHECK(!FDeviceView::Open(R.Graph,R.Caps,Binding.Candidate,
                        FLayout(Slots-1,Widths),{0,1}).Buffer().IsValid());
                    auto Open=OpenStep(R);
                    CHECK(Open && !HasProducer(*Open));
                    Old=Open->Candidate;
                    auto Input=Batch;
                    if (BadBatch)
                    {
                        if (Step==2) Input.back().Height+=1.0f;
                        else Input.at(1).Lane=Slots;
                    }
                    const auto Recorded=Plan.Record(R,{Pipeline,std::move(Input)});
                    Pair=FTransition::Capture(R);
                    CHECK(Pair.BelongsTo(R.Graph)==Recorded);
                    if (Recorded)
                    {
                        CHECK(HasProducer(*Open) && !OpenStep(R));
                        CHECK(Pair.Step()==Step && Pair.Current().Buffer()==Binding.Candidate
                            && Pair.Previous().Buffer()==Binding.Previous);
                    }
                    return Recorded;
                };
                const auto Output=State.RecordRDG(Graph.View(),From,Step,Seed,Record);
                if (BadBatch)
                {
                    CHECK(!Output.IsValid());
                    Graph.Abort();
                    CHECK(State.Poll()==EPublication::Idle && State.Step()==From);
                    BadBatch=false;
                    continue;
                }
                CHECK(Output.IsValid() && State.Poll()==EPublication::Pending && State.Step()==From);
                const auto Ticket=Ring.Acquire(Bytes);
                CHECK(Ticket && RecordReadback(Graph.View(),Output,Ticket.Destination,DownloadDesc));
                if (Cancel)
                {
                    // A second write after the handoff must invalidate the
                    // read-only transition, even for the original graph.
                    CHECK(Pair.BelongsTo(Graph.View()));
                    const auto Target=Step==5 ? Pair.Previous().Buffer() : Output;
                    CHECK(Graph.AddPass("Particle.UnexpectedWriter",[Target](IRDGPassBuilder& Pass)->FRDGExecuteFn
                    {
                        if (!Pass.WriteBuffer(Target,ERHIBufferState::StorageReadWrite)) return {};
                        return [](const FRDGPassContext&){};
                    }));
                    CHECK(!Graph.HasBuildError() && !Pair.BelongsTo(Graph.View()) && !State.Candidate(Graph.View()));
                    Graph.Abort();
                    CHECK(State.Poll()==EPublication::Cancelled && State.Step()==From && Ring.Cancel(Ticket));
                    Cancel=false;
                    ++Cancelled;
                    continue;
                }
                const auto Execution=Graph.Execute(Tasks);
                CHECK(Execution && Ring.Commit(Ticket,Execution));
                Tasks.Wait(Execution.Task);
                CHECK(State.Step()==From && State.Poll()==EPublication::Accepted && State.Step()==Step);
                CHECK(Execution.Slot<Uses.size() && RDG.GetLastCompileStats().ExecutedPassCount==2);
                ++Uses[Execution.Slot];
                Passes+=2;
                const auto After=Device.GetCounters();
                CHECK(Before.Readbacks==After.Readbacks && Before.BlockingUploads==After.BlockingUploads);
                const U Newborn=Batch.empty()?0u:static_cast<U>(Batch.size()-1)*Births;
                Born+=Newborn;
                Retired+=static_cast<U>(Reference.Rows().Size()+Newborn-Next.Rows().Size());
                for (const auto Hits:Next.Rows().Column<3>()) if (Hits) ++ContactRows;
                if (Prior.Ticket) Compare(Ring,Prior);
                Reference=std::move(Next);
                Prior={Ticket,Reference};
                break;
            }
        }
        Compare(Ring,Prior);
        CHECK(Born==96 && Retired==Born && ContactRows && !Reference.Rows().Size());
        CHECK(Cancelled==3 && Uses[0]>1 && Uses[1]>1 && Passes==22);
        std::printf("ComputeGPUParticles steps=11 slots=%u/%u born=%u retired=%u rows_with_contacts=%u "
            "cancelled=%u rejected=2 passes=%u words_checked=%zu mismatch=0\n",
            Uses[0],Uses[1],Born,Retired,ContactRows,Cancelled,Passes,Initial.size()*11);
    }

    int OnRun() override
    {
        auto Device=GetRHI();
        auto Compiler=GetShaderCompiler();
        auto Graphs=GetRDGService();
        if (!Device || !Graphs || !Compiler) return 1;
        FRHIInitDesc Init{};
        Init.FramesInFlight=2;
        Init.ParallelWorkerSlots=WorkerPool().GetParallelSlotCount();
        if (!Device->Initialize(std::move(Init))) return 1;
        std::array<FRHIBufferHandle,2> Resident{},Downloads{};
        bool Ok=false;
        try
        {
            CHECK(!Device->HasPresentationSurface() && Graphs->Initialize(WorkerPool()));
            CHECK(Graphs->GetSlotCount()==2 && TaskSystem().Advance(1).Frame==1);
            for (auto& B:Resident) CHECK((B=Device->CreateBuffer(ResidentDesc)).IsValid());
            for (auto& B:Downloads) CHECK((B=Device->CreateBuffer(DownloadDesc)).IsValid());
            std::string Error;
            const auto Shader=Compiler->Compile<FMove>(Error);
            if (!Shader) std::fprintf(stderr,"%s\n",Error.c_str());
            CHECK(Shader);
            const auto Pipeline=Graphs->GetOrCreateComputePipeline(Shader);
            CHECK(Pipeline.IsValid());
            FBufferState State(Resident,ResidentDesc);
            FRing Ring(*Device,Downloads,Bytes);
            Run(*Device,*Graphs,Pipeline,State,Ring);
            Ok=true;
        }
        catch (const std::exception& E) { std::fprintf(stderr,"ComputeGPUParticles: %s\n",E.what()); }
        catch (...) { std::fprintf(stderr,"ComputeGPUParticles: unexpected failure\n"); }
        if (Graphs->IsInitialized() && !Graphs->WaitForSubmissions()) Ok=false;
        if (Device->WaitIdle())
        {
            for (auto B:Downloads) if (B.IsValid()) Device->DestroyBuffer(B);
            for (auto B:Resident) if (B.IsValid()) Device->DestroyBuffer(B);
        }
        else Ok=false;
        Graphs->Shutdown();
        const auto Counters=Device->GetCounters();
        Device->ShutdownDevice();
        return Ok && !Counters.ValidationErrors && !Counters.ValidationWarnings?0:1;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FGPUParticleCases)
