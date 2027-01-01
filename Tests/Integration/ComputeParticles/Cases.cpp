// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeParticles/Simulation.h>
#include <ComputeGraph/Graph.h>

#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace Maho::ComputeParticles;

void Check(bool Success,const char* Label)
{
    if (!Success) throw std::runtime_error(Label);
}

struct FSignal
{
    std::uint64_t Step{}, Sequence{};
    int Height{}, Speed{};
    bool operator==(const FSignal&) const = default;
};

void WindowCases()
{
    constexpr FSchedule Rules{3,2,2,12};
    const std::array<FSignal,2> First{{{7,60,3,-2},{7,40,2,-1}}};
    TEventHistory<FSignal> H;
    Check(H.Merge(Rules,7,First) && H.Events()[0].Sequence==40,"ordered batch");
    Check(H.Merge(Rules,7,First) && H.Events().size()==2,"redelivery");
    auto Conflict=First;
    ++Conflict[0].Speed;
    const auto Stable=H;
    Check(!H.Merge(Rules,7,Conflict) && H==Stable,"conflicting payload");
    Check(!H.Merge(Rules,6,{}) && H==Stable,"backward timeline");
    const std::array<FSignal,1> Overflow{{{7,61,2,-1}}};
    Check(!H.Merge(Rules,7,Overflow) && H==Stable,"step count");
    const std::array<FSignal,1> Second{{{8,60,8,2}}};
    Check(!H.Merge(Rules,7,Second) && H==Stable,"future event");
    Check(H.Merge(Rules,8,Second) && H.Events().size()==3,"incremental history");
    const std::array<FSignal,2> Interleaved{{{8,10,3,4},First[1]}};
    Check(H.Merge(Rules,8,Interleaved) && H.Events().size()==4 && H.Events()[2].Sequence==10,
          "interleaved delta skipped an old record");
    Check(H.Merge(Rules,8,H.Events()) && H.Events().size()==4,"self redelivery");
    Check(H.Merge(Rules,9,{}) && H.Events().size()==4,"inclusive last step");
    Check(H.Merge(Rules,10,First) && H.Events().size()==2,"expired duplicates");
    Check(H.Merge(Rules,11,{}) && H.Events().empty(),"window eviction");
    Check(!FSchedule{3,2,2,11}.Valid() &&
          !FSchedule{4,1,0,1}.Valid() &&
          !FSchedule{4,2,std::numeric_limits<std::uint32_t>::max(),12}.Valid(),"checked arithmetic");
    TDataSet<int,float> Data(2);
    Check(!Data.Reserve(3) && Data.Reserve(2),"reserve guard");
    Check(EmitBurst(First[0],1,2,Data,[](FIdentity Key,auto& Row){
        Row={static_cast<int>(Key.Ordinal),.75f};
        return true;
    }),"bounded emission");
    Check(!Data.Append({8,0,0,1},{2,.3f}) && Data.Size()==2 &&
          Data.Column<0>()[1]==1 && Data.Column<1>()[0]==.75f,"bounded columns");
}

void BurstCases()
{
    TDataSet<int,float> Data(4);
    Check(!Data.Append({1,1,0,0},{0,0.f}) && Data.Append({1,1,0,1},{9,1.f}),"invalid generation");
    const auto Original=Data;
    const FSignal Event{1,2,0,0};
    const auto SpawnRow=[](FIdentity K,auto& Row){ Row={int(K.Ordinal),1.f}; return true; };
    Check(!EmitBurst(Event,1,4,Data,SpawnRow) && !EmitBurst(Event,0,1,Data,SpawnRow) &&
          !EmitBurst(Event,2,1,Data,SpawnRow) && Data==Original,"invalid burst changed rows");
    Check(!EmitBurst(Event,1,3,Data,[](FIdentity K,auto&){return K.Ordinal!=2;}) &&
          Data==Original,"rejected burst left partial columns");
    bool Threw=false;
    try
    {
        (void)EmitBurst(Event,1,3,Data,[](FIdentity K,auto&){
            if (K.Ordinal==1) throw std::runtime_error("spawn interrupted");
            return true;
        });
    }
    catch (const std::runtime_error&) { Threw=true; }
    Check(Threw && Data==Original && EmitBurst(Event,1,3,Data,SpawnRow) &&
          Data.Find({1,2,2,1})==3 && !Data.Find({1,2,2,2}),"burst rollback and retry");
}

using FTrail=std::array<int,3>;
using FColumns=TDataSet<int,int,FTrail>;
using FState=TSimulation<FSignal,FColumns>;
constexpr FSchedule RulesForDrops{4,3,1,12};

bool Spawn(const FSignal& Event,FIdentity,FColumns::FRow& Row)
{
    Row={Event.Height,Event.Speed,FTrail{Event.Height,Event.Height,Event.Height}};
    return true;
}

// This particular consumer stores a short strip and emits a new source after ground contact.
// The generic transition knows nothing about positions, material fields, contacts or rendering.
struct FFall
{
    std::uint64_t Step;
    bool Fail{};
    template<class TSink>
    EResponse operator()(FIdentity Key,FColumns::FRow& Row,const TSink& Send) const
    {
        auto& [Height,Speed,Trail]=Row;
        Height+=Speed;
        Trail={Trail[1],Trail[2],Height};
        if (Height<0)
        {
            if (!Send(FSignal{Step+1,100+Key.Sequence,0,-Speed})) return EResponse::Reject;
            return Fail ? EResponse::Reject : EResponse::Retire;
        }
        return EResponse::Keep;
    }
};

void StatefulCases()
{
    const std::array<FSignal,2> Input{{{5,1,1,-2},{5,3,8,-1}}};
    FState Beginning,AtFive,Six,Seven;
    Check(Beginning.Advance(RulesForDrops,5,Input,Spawn,FFall{5},AtFive) &&
          AtFive.Rows().Size()==2 && AtFive.Pending().empty(),"initial step");
    Check(AtFive.Advance(RulesForDrops,6,{},Spawn,FFall{6},Six) &&
          Six.Rows().Size()==1 && Six.Pending().size()==1 && Six.Pending()[0].Step==7 &&
          Six.Rows().Column<2>()[0]==FTrail{8,8,7},"contact and pending child");
    const auto Survivor=AtFive.Rows().Keys()[1];
    Check(AtFive.Rows().Find(Survivor)==1 && Six.Rows().Find(Survivor)==0 &&
          !Six.Rows().Find(AtFive.Rows().Keys()[0]),"stable identity after retirement");
    auto Candidate=AtFive;
    Check(!AtFive.Advance(RulesForDrops,6,{},Spawn,FFall{6,true},Candidate) && Candidate==AtFive,
          "failed update published contact");
    Check(AtFive.Advance(RulesForDrops,6,{},Spawn,FFall{6},Candidate) && Candidate==Six,
          "retry changed collision or history");
    Check(Six.Advance(RulesForDrops,6,{},Spawn,FFall{6},Candidate) && Candidate==Six,
          "repeated update changed confirmed state");
    const std::array<FSignal,1> ChildCopy{{Six.Pending()[0]}};
    auto Conflict=ChildCopy;
    ++Conflict[0].Height;
    Check(!Six.Advance(RulesForDrops,7,Conflict,Spawn,FFall{7},Candidate) && Candidate==Six,
          "conflict between external event and deferred event");
    Check(Six.Advance(RulesForDrops,7,ChildCopy,Spawn,FFall{7},Seven) &&
          Seven.Rows().Size()==2 && Seven.Pending().empty() &&
          Seven.Rows().Keys()[1].Sequence==101 &&
          Seven.Rows().Column<2>()[0]==FTrail{8,7,6},"next-step delivery");
    const std::array<FSignal,1> Late{{{7,9,30,1}}};
    auto Revised=Seven;
    Check(Seven.Advance(RulesForDrops,7,Late,Spawn,FFall{7},Revised) &&
          Revised.Rows().Size()==3 && Revised.Rows().Keys()[1].Sequence==9 &&
          Revised.Rows().Keys()[2].Sequence==101 &&
          Revised.Rows().Column<2>()[0]==FTrail{8,7,6},"late birth integrated twice");
    Check(Revised.Advance(RulesForDrops,7,Late,Spawn,FFall{7},Candidate) && Candidate==Revised,
          "duplicate late event");
    Check(!Revised.Advance(RulesForDrops,9,{},Spawn,FFall{9},Candidate) && Candidate==Revised,
          "unexpected stateful skip");
    Check(Revised.Advance(RulesForDrops,8,{},Spawn,FFall{8},Candidate) &&
          Candidate.Rows().Column<2>()[0]==FTrail{7,6,5},"rolling history");
    Check(Candidate.Advance(RulesForDrops,9,{},Spawn,FFall{9},Candidate) &&
          Candidate.Rows().Size()==2 && Candidate.Rows().Keys()[0].Step==7,"exclusive lifetime");
    const auto Before=AtFive.Rows().Keys()[0];
    const auto OldTicket=Six.Ticket(5);
    Check(Six.Restart() && Six.Rows().Size()==0 && Six.Pending().empty() && !Six.Events().Ready(),
          "restart leaked state");
    const auto Stable=Candidate;
    Check(!Six.Advance(RulesForDrops,OldTicket,Input,Spawn,FFall{5},Candidate) &&
          !Six.Advance(RulesForDrops,5,Input,Spawn,FFall{5},Candidate) &&
          Candidate==Stable,"replayed input crossed restart");
    Check(Six.Advance(RulesForDrops,Six.Ticket(5),Input,Spawn,FFall{5},Candidate) &&
          Candidate.Rows().Keys()[0].Generation!=Before.Generation &&
          !Candidate.Rows().Find(Before) &&
          Candidate.Rows().Column<2>()==AtFive.Rows().Column<2>(),"restart identity");
    auto WrongStep=[](FIdentity,FColumns::FRow&,const auto& Send)
    {
        Send(FSignal{6,8,1,1});
        return EResponse::Keep;
    };
    auto TooMany=[](FIdentity,FColumns::FRow&,const auto& Send)
    {
        for (std::uint64_t I=0; I<4; ++I) Send(FSignal{7,I+10,1,1});
        return EResponse::Keep;
    };
    Check(!AtFive.Advance(RulesForDrops,6,{},Spawn,WrongStep,Candidate),"same-step feedback");
    Check(!AtFive.Advance(RulesForDrops,6,{},Spawn,TooMany,Candidate),"child budget");
    Check(!AtFive.Advance({3,3,1,12},5,{},Spawn,FFall{5},Candidate),"empty replay changed schedule");
    constexpr auto Last=std::numeric_limits<std::uint64_t>::max();
    const std::array<FSignal,1> Edge{{{Last-1,Last,1,0}}};
    FState End;
    Check(End.Advance(RulesForDrops,Last-1,Edge,Spawn,FFall{Last-1},End),"last source");
    const auto Wrap=[](FIdentity,auto&,const auto& Send){ Send(FSignal{0,1,0,0}); return EResponse::Keep; };
    Check(!End.Advance(RulesForDrops,Last,{},Spawn,Wrap,End) && End.Events().Now()==Last-1 &&
          End.Advance(RulesForDrops,Last,{},Spawn,FFall{Last},End) &&
          !End.Advance(RulesForDrops,0,{},Spawn,FFall{0},End),"timeline overflow");
}

// Count payload moves, not clock ticks. A sorted-vector insertion per child
// moves more than eight million events for a reverse batch of 4096.
struct FCounted
{
    static inline std::size_t Copies{};
    FCounted()=default;
    FCounted(const FCounted&) { ++Copies; }
    FCounted& operator=(const FCounted&) { ++Copies; return *this; }
    bool operator==(const FCounted&) const = default;
};
struct FPressure
{
    std::uint64_t Step, Sequence;
    FCounted Payload{};
    bool operator==(const FPressure&) const = default;
};

void Pressure()
{
    constexpr std::uint32_t N=4096;
    constexpr FSchedule Limits{4,N,1,4*N};
    TSimulation<FPressure,TDataSet<unsigned>> State;
    std::vector<FPressure> Events;
    for (unsigned I=0; I<N; ++I) Events.push_back({0,I});
    const auto Birth=[](const FPressure& E,FIdentity,auto& Row){ Row={unsigned(E.Sequence)}; return true; };
    const auto Impact=[](FIdentity Key,auto&,const auto& Send){
        FPressure Child{2,N-1-Key.Sequence};
        return Send(Child) && Send(Child) ? EResponse::Retire : EResponse::Reject;
    };
    Check(State.Advance(Limits,0,Events,Birth,Impact,State),"stress initial batch");
    FCounted::Copies=0;
    Check(State.Advance(Limits,1,{},Birth,Impact,State) && State.Rows().Size()==0 &&
          State.Pending().size()==N && FCounted::Copies<16*N,"reverse child movement");
    const auto Copies=FCounted::Copies;
    Check(State.Advance(Limits,1,{},Birth,Impact,State) && FCounted::Copies==Copies,"empty retry copied state");
    Check(State.Advance(Limits,2,State.Pending(),Birth,Impact,State) && State.Rows().Size()==N &&
          State.Pending().empty() && State.Events().Events().size()==2*N,"redelivered child batch");
    for (unsigned I=0; I<N; ++I)
        Check(State.Rows().Column<0>()[I]==I && State.Rows().Keys()[I]==FIdentity{2,I,0,1},"child order");
    std::printf("ComputeParticles reverse_children=%u payload_copies=%zu empty_retry_copies=0\n",N,Copies);
}

void GraphCases()
{
    using namespace Maho::Compute;
    FGraph G;
    const auto Previous=G.Input<FState>("Drops.Previous");
    const auto Step=G.Input<FStepTicket>("Drops.Step");
    const auto Fail=G.Input<bool>("Drops.RejectTransport");
    const auto Next=G.Add<FState>("Drops.Advance",{Previous,Step},[](FContext& Ctx){
        FState Out;
        const auto Now=Ctx.Read<FStepTicket>(1);
        return Ctx.Read<FState>(0).Advance(RulesForDrops,Now,{},Spawn,FFall{Now.Step},Out)
            && Ctx.Write(std::move(Out));
    });
    const auto Count=G.Add<std::size_t>("Drops.ContactCount",{Next,Fail},[](FContext& Ctx){
        return !Ctx.Read<bool>(1) && Ctx.Write(Ctx.Read<FState>(0).Pending().size());
    });
    FInstance Instance;
    std::string Error;
    Check(G.Compile(Error),"graph compile");
    FState First,Confirmed;
    const std::array<FSignal,1> Events{{{10,1,0,-1}}};
    Check(First.Advance(RulesForDrops,10,Events,Spawn,FFall{10},Confirmed),"fixture");
    for (int Attempt=0; Attempt<4; ++Attempt)
    {
        FRun Run(G,Instance);
        const bool Reject=Attempt==0;
        Check(Run.Bind(Previous,1,Confirmed) && Run.Bind(Step,1,Confirmed.Ticket(11)) &&
              Run.Bind(Fail,Reject ? 1 : 2,Reject) && Run.Require(Count),"bind graph");
        if (Reject)
        {
            Check(!Run.Execute() && !Run.Get<FState>(Next) && !Run.Commit(),"failed sink published");
            continue;
        }
        Check(Run.Execute(),"graph retry");
        const auto Out=Run.Get<FState>(Next);
        const auto N=Run.Get<std::size_t>(Count);
        Check(Out && N && *N==1 && Out->Rows().Size()==0 && Out->Pending()[0].Step==12,
              "graph delayed delivery");
        Check(Run.Stats().Executed==(Attempt==3 ? 0u:2u),"invalid cached transition");
        if (Attempt==1) Run.Cancel();
        else Check(Run.Commit(),"graph commit");
    }
    const auto Stale=Confirmed.Ticket(11);
    Check(Confirmed.Restart() && Confirmed.Advance(RulesForDrops,Confirmed.Ticket(10),Events,
          Spawn,FFall{10},Confirmed),"new generation");
    FRun Replay(G,Instance);
    Check(Replay.Bind(Previous,2,Confirmed) && Replay.Bind(Step,1,Stale) && Replay.Require(Next)
          && !Replay.Execute() && !Replay.Commit(),"graph replayed stale input");
    FRun Fresh(G,Instance);
    Check(Fresh.Bind(Previous,2,Confirmed) && Fresh.Bind(Step,2,Confirmed.Ticket(11)) &&
          Fresh.Require(Next) && Fresh.Execute() && Fresh.Stats().Executed==1 && Fresh.Commit() &&
          Fresh.Get<FState>(Next)->Generation()==2,"generation change failed to invalidate cache");
}
}

int main()
{
    try
    {
        WindowCases();
        BurstCases();
        StatefulCases();
        Pressure();
        GraphCases();
        std::puts("ComputeParticleCases PASS");
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr,"ComputeParticleCases FAIL %s\n",Error.what());
        return 1;
    }
}
