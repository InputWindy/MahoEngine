// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeCPU/Batch.h>
#include <ComputeGraph/Timeline.h>
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/EngineBase.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <vector>
#include <optional>

namespace
{
using namespace Maho;
using namespace Maho::Compute;
#define REQUIRE(Expr) do { if (!(Expr)) { std::fprintf(stderr, "ComputeGraph case %d: %s\n", __LINE__, #Expr); \
    throw std::runtime_error("compute test"); } } while(false)

using FPose = std::array<int, 2>;
using FCard = std::array<int, 4>;
FPose Sample(int Time) { return {2 * Time, 2 * Time + 5}; }
int TipOf(const FPose& Pose) { return Pose[1] + 3; }
int Fire(int Count, int Time) { return Count * 3 + Time; }
FCard Expand(int Center, int Direction)
{
    return {Center - Direction, Center + Direction, Center + Direction, Center - Direction};
}

struct FScene
{
    FGraph Graph;
    FPort Time = Graph.Input<int>("Time");
    FPort Events = Graph.Input<int>("Impacts");
    FPort Camera = Graph.Input<int>("Facing", true);
    FPort Pose = Graph.Add<FPose>("Pose", {Time}, [](FContext& C) { return C.Write(Sample(C.Read<int>(0))); });
    FPort Tip = Graph.Add<int>("Socket", {Pose}, [](FContext& C) { return C.Write(TipOf(C.Read<FPose>(0))); });
    FPort Skin = Graph.Add<int>("Palette", {Pose}, [](FContext& C) { return C.Write(C.Read<FPose>(0)[0]); });
    FPort Particles = Graph.Add<int>("Particles", {Events, Time}, [](FContext& C)
    {
        return C.Write(Fire(C.Read<int>(0), C.Read<int>(1)));
    });
    FPort Card = Graph.Add<FCard>("Card", {Particles, Camera}, [](FContext& C)
    {
        return C.Write(Expand(C.Read<int>(0), C.Read<int>(1)));
    });

    void Inputs(FRun& Run, int Count = 2, int Facing = 2) const
    {
        REQUIRE(Run.Bind(Time, 11, 11) && Run.Bind(Events, Count, Count));
        REQUIRE(Run.Bind(Camera, 1, 1, 101) && Run.Bind(Camera, Facing, Facing, 102));
        REQUIRE(Run.Require(Card,102) && Run.Require(Card,101) && Run.Require(Card,102));
        REQUIRE(Run.Require(Skin,101) && Run.Require(Tip) && Run.Require(Skin,102));
    }
    void Verify(const FRun& Run, int Count = 2, int Facing = 2) const
    {
        const auto Direct = Sample(11);
        REQUIRE(*Run.Get<int>(Tip) == TipOf(Direct) && *Run.Get<int>(Skin,102) == Direct[0]);
        REQUIRE(*Run.Get<FCard>(Card,101) == Expand(Fire(Count,11),1));
        REQUIRE(*Run.Get<FCard>(Card,102) == Expand(Fire(Count,11),Facing));
        REQUIRE(!Run.Get<FCard>(Card,103) && !Run.Get<float>(Card,101));
    }
};

void Projections(FTaskSystem& Tasks)
{
    FScene S;
    std::string Error;
    REQUIRE(S.Graph.Compile(Error));
    FInstance A, B;
    FRun Empty(S.Graph,A);
    REQUIRE(ScheduleCPU(Empty,Tasks) && !Empty.Stats().Tasks && !Empty.Stats().Executed);
    FRun Serial(S.Graph,B);
    S.Inputs(Serial);
    REQUIRE(Serial.Execute() && Serial.Stats().Executed == 6 && Serial.Commit());
    S.Verify(Serial);
    FRun Parallel(S.Graph,A);
    S.Inputs(Parallel);
    REQUIRE(ScheduleCPU(Parallel,Tasks) && Parallel.Stats().Tasks == 6);
    S.Verify(Parallel);
    REQUIRE(Parallel.Commit() && !Parallel.Commit());
    FRun Late(S.Graph,A);
    S.Inputs(Late,3);
    REQUIRE(ScheduleCPU(Late,Tasks) && Late.Stats().Executed == 3 && Late.Stats().Reused == 3);
    S.Verify(Late,3);
    REQUIRE(Late.Commit());
    FRun Camera(S.Graph,A);
    S.Inputs(Camera,3,4);
    REQUIRE(Camera.Execute() && Camera.Stats().Executed == 1 && Camera.Stats().Reused == 5);
    REQUIRE(Camera.Explain(S.Card,102)->Reason == EDecision::InputsChanged);
    REQUIRE(Camera.Explain(S.Card,101)->Reason == EDecision::Reused);
    REQUIRE(Camera.Explain(S.Time)->Reason == EDecision::Bound && !Camera.Explain(S.Card,103));
    S.Verify(Camera,3,4);
    Camera.Cancel();
    REQUIRE(!Camera.Commit() && !Camera.Get<FCard>(S.Card,102));
    FRun Retry(S.Graph,A);
    S.Inputs(Retry,3,4);
    REQUIRE(Retry.Execute() && Retry.Stats().Executed == 1 && Retry.Commit());
    FRun Old(S.Graph,B);
    S.Inputs(Old);
    REQUIRE(Old.Execute() && Old.Stats().Reused == 6);
    B.Reset();
    REQUIRE(!Old.Commit());
    FRun Unseen(S.Graph,B);
    REQUIRE(Unseen.Bind(S.Time,11,11) && Unseen.Require(S.Tip));
    REQUIRE(Unseen.Execute() && Unseen.Stats().Executed == 2 && !Unseen.Get<int>(S.Particles));
    FRun Baked(S.Graph,B);
    REQUIRE(Baked.Bind(S.Pose,58,Sample(11)) && Baked.Require(S.Tip) && Baked.Execute());
    REQUIRE(Baked.Stats().Executed == 1 && *Baked.Get<int>(S.Tip) == 30);
    REQUIRE(!Baked.Explain(S.Time) && Baked.Explain(S.Tip)->Reason == EDecision::Cold);
    std::printf("Compute.Graph baseline=direct serial=6 cpu_tasks=6 new_events=3 new_view=1 empty=0 headless=2\n");
}

void Columns(FTaskSystem& Tasks)
{
    FGraph Graph;
    auto Count = Graph.Input<int>("Rows");
    auto Input = Graph.Map("Build",[](int N)
    {
        std::vector<int> Values;
        for (int I = 0; I < N; ++I) Values.push_back(I);
        if (N < 0) Values.push_back(N);
        return Values;
    },Count);
    auto Column = Graph.MapRows("Transform",Input,65537,256,[](int X)
    {
        if (X < 0) throw std::runtime_error("Reject row");
        return X*2;
    });
    auto Tail = Graph.Map("Last",[](const std::vector<int>& V){return V.empty() ? -1 : V.back();},Column);
    std::string Error;
    REQUIRE(Graph.Compile(Error));
    FInstance State;
    for (int N : {0,65537,65537,-1,65538,65537})
    {
        FRun Run(Graph,State);
        REQUIRE(Run.Bind(Count,static_cast<FRevision>(N),N) && Run.Require(Tail));
        const bool Ok = ScheduleCPU(Run,Tasks);
        if (N < 0 || N > 65537)
        {
            REQUIRE(!Ok && !Run.Commit() && !Run.Get<int>(Tail));
            continue;
        }
        REQUIRE(Ok && Run.Commit() && *Run.Get<int>(Tail) == (N ? 2*(N-1) : -1));
        REQUIRE(Run.Stats().Chunks == (N && !Run.Stats().Reused ? 257u : 0u));
        const auto Rows = Run.Get<std::vector<int>>(Column);
        for (int I=0; I<N; ++I) REQUIRE((*Rows)[I]==2*I);
    }
    std::puts("Compute.Graph columns=65537 chunks=257 tail=1");
}

void Mixed(FTaskSystem& Tasks)
{
    FGraph Graph;
    const auto Input = Graph.Input<int>("Versioned");
    const auto Angle = Graph.Input<int>("Angle",true);
    const auto CPU = Graph.Map("Convert", [](int I){ return 2*I; },Input);
    const auto View = Graph.Add<int>("ByView",{CPU,Angle},[Count=0](FContext& C) mutable
    {
        return C.Write(C.Read<int>(0) + C.Read<int>(1) + Count++);
    });
    const auto Device = Graph.Add<int>("Record",{View},[](FContext& C){return C.Write(C.Read<int>(0));},
                                       1,EPolicy::Transient);
    std::string Error;
    REQUIRE(Graph.Compile(Error));
    FInstance Inst;
    const TSample<int> Source{std::make_shared<const int>(7),3,10};
    FRun Mismatch(Graph,Inst);
    REQUIRE(Mismatch.BindSample(Input,Source,{12,2}));
    REQUIRE(Mismatch.Request({CPU,0,FSampleTime{12,2}}));
    REQUIRE(Mismatch.Request({CPU,0,FSampleTime{12,0}}));
    REQUIRE(!Mismatch.Prepare() && !Mismatch.Stats().Executed);
    FRun CannotBypass(Graph,Inst);
    REQUIRE(!CannotBypass.Bind(Device,4,42,1));
    FRun HostOnly(Graph,Inst);
    REQUIRE(!HostOnly.Request({Device,1,{},EDeadline::Host}) && !HostOnly.Stats().Tasks);
    // A wide window may accept a composite of two times. A narrower demand must
    // still see the newer dependency when the composite is reused.
    for (const auto Target : {12u,11u})
    {
        FRun Composite(Graph,Inst);
        REQUIRE(Composite.BindSample(Input,Source,{12,2}));
        REQUIRE(Composite.BindSample<int>(Angle,{std::make_shared<const int>(1),2,12},{12,0},1));
        REQUIRE(Composite.Request({Device,1,FSampleTime{Target,2}}));
        if (Target == 12)
        {
            REQUIRE(Composite.Request({CPU,0,FSampleTime{12,2},EDeadline::Host}) && Composite.Prepare());
            const auto Why = Composite.Explain(Device,1);
            REQUIRE(Why && Why->Reason == EDecision::Transient && Why->OldestStep==10 && Why->NewestStep==12);
            REQUIRE(ScheduleMixed(Composite,Tasks) && Composite.ActualStep(Device,1)==10 && Composite.Commit());
        }
        else REQUIRE(!Composite.Prepare() && Composite.Stats().Reused==2 && !Composite.Stats().Tasks);
    }
    Inst.Reset();
    for (int Pass=0;Pass<2;++Pass)
    {
        FRun Run(Graph,Inst);
        REQUIRE(Run.BindSample(Input,Source,{12,2}));
        for (int V : {1,2})
        {
            REQUIRE(Run.Bind(Angle,1,V,V));
            REQUIRE(Run.Request({Device,std::uint64_t(V),FSampleTime{12,2}}));
        }
        REQUIRE(ScheduleMixed(Run,Tasks));
        REQUIRE(*Run.Get<int>(Device,1)==15 && *Run.Get<int>(Device,2)==16);
        REQUIRE(Run.Stats().Tasks == (Pass==0 ? 3u : 0u));
        REQUIRE(Run.Stats().Executed == (Pass==0 ? 5u : 2u));
        REQUIRE(Run.ActualStep(Device,1)==10 && Run.Commit());
    }
}

void Handoffs()
{
    FGraph G;
    const auto A = G.Input<int>("A"), B = G.Input<int>("B");
    const auto Sum = G.Map("Sum", [](int X, int Y) { return X + Y; }, A, B);
    const auto GPU = G.Add<int>("Record",{Sum},[](FContext& C){ return C.Write(C.Read<int>(0)); },
                                1,EPolicy::Transient);
    std::string Error;
    REQUIRE(G.Compile(Error));
    FInstance Origin;
    FRun Source(G,Origin);
    REQUIRE(Source.BindSample<int>(A,{std::make_shared<const int>(8),8,8},{8,0}));
    REQUIRE(Source.BindSample<int>(B,{std::make_shared<const int>(10),10,10},{10,0}));
    REQUIRE(Source.Request({GPU,0,FSampleTime{10,2}}) && Source.Execute() && Source.ActualStep(Sum)==8u);
    REQUIRE(!Source.Deliver(Sum) && Source.Commit() && !Source.Deliver(GPU));
    const auto Batch = Source.Deliver(Sum);
    REQUIRE(Batch && Batch->Identity().OldestStep()==8u && Batch->Identity().NewestStep()==10u);
    FGraph Dest;
    const auto Input = Dest.Input<int>("Received");
    const auto Tagged = Dest.Input<int>("Height",false,"metres",1);
    const auto Copy = Dest.Map("Copy",[](int I){ return I; },Input);
    const auto Evolved = Dest.Evolve("Next",Input,[](int I){ return I+1; });
    REQUIRE(!Dest.Evolves(Input,Evolved));
    FKernelDesc Fixed{"Fixed"};
    Fixed.AllowOverride = false;
    const auto Locked = Dest.Add<int>(Fixed,{},[](FContext& C){ return C.Write(4); });
    REQUIRE(Dest.Compile(Error,{false}));
    FPort Expired;
    {
        FGraph Foreign;
        Expired = Foreign.Input<int>("Temp");
        REQUIRE(Expired.IsValid() && !Dest.Describe(Expired) && !Dest.Evolves(Expired,Evolved));
    }
    REQUIRE(!Expired.IsValid() && !Dest.Describe(Expired) && !Dest.Evolves(Input,Expired));
    REQUIRE(Dest.Evolves(Input,Evolved) && !Dest.Evolves(Tagged,Evolved));
    REQUIRE(!Dest.Evolves(Evolved,Input) && !Dest.Evolves(Input,Copy) && !Dest.Evolves(A,Evolved));
    REQUIRE(!Dest.Describe(A) && !Dest.Describe(Locked)->AllowOverride);
    FInstance Target;
    Target.Reset(8);
    FRun WrongTag(Dest,Target), WrongTime(Dest,Target), Prior(Dest,Target);
    REQUIRE(!WrongTag.BindDelivery(Tagged,*Batch));
    REQUIRE(!WrongTime.BindDelivery(Input,*Batch,FSampleTime{8,0}));
    REQUIRE(Prior.AdvanceFrom(8) && Prior.BindDelivery(Input,*Batch) && Prior.Require(Evolved) && !Prior.Prepare());
    FRun Direct(Dest,Target), Shared(Dest,Target), Point(Dest,Target), Transfer(Dest,Target);
    REQUIRE(!Direct.Bind(Locked,7,8) && !Shared.BindShared(Locked,7,std::make_shared<const int>(8)));
    REQUIRE(!Point.BindSample<int>(Locked,{std::make_shared<const int>(8),7,8},{8,0}));
    REQUIRE(!Transfer.BindDelivery(Locked,*Batch));
    FRun Wide(Dest,Target);
    REQUIRE(Wide.BindDelivery(Input,*Batch,FSampleTime{10,2}) && Wide.Require(Copy));
    REQUIRE(Wide.PrepareHost() && Wide.Execute() && *Wide.Get<int>(Copy)==18 && Wide.Commit());
    REQUIRE(Wide.Deliver(Input)->Identity()==Batch->Identity());
    // A fresh handoff of the same source must hit the cache without losing its upper time bound.
    FRun Hit(Dest,Target);
    REQUIRE(Hit.BindDelivery(Input,*Source.Deliver(Sum)) && Hit.Require(Copy) && Hit.Execute());
    REQUIRE(Hit.Stats().Reused==1 && Hit.Identity(Copy)==Wide.Identity(Copy) && Hit.Commit());
    FRun Precise(Dest,Target);
    REQUIRE(Precise.BindDelivery(Input,*Batch) && Precise.Request({Copy,0,FSampleTime{8,0}}));
    REQUIRE(!Precise.Prepare());
    std::puts("Compute.Graph handoff=[8,10] exact8=rejected cached=1");
}

void CacheOrigins()
{
    FGraph G;
    const auto Src = G.Input<int>("Source");
    const auto Mid = G.Map("Mid",[](int I){ return I+1; },Src);
    const auto View = G.Input<int>("View",true);
    const auto Probe = G.Add<FValueIdentity>("CacheKey",{Mid},[](FContext& C)
    {
        return C.InputRevision(0)==1 && C.Write(C.InputIdentity(0));
    });
    std::string Error;
    REQUIRE(G.Compile(Error));
    FInstance World;
    FRun First(G,World);
    REQUIRE(First.Bind(Src,100,3) && First.Require(Probe) && First.Execute() && First.Commit());
    const auto Computed = First.Deliver(Mid);
    REQUIRE(Computed && *First.Get<int>(Mid)==4 && !Computed->Identity().Supplied());
    REQUIRE(*First.Get<FValueIdentity>(Probe)==Computed->Identity());
    FRun Second(G,World);
    REQUIRE(Second.Bind(Mid,1,42) && Second.Require(Probe));
    for (unsigned I : {1u,2u}) REQUIRE(Second.Bind(View,1,int(I),I) && Second.Require(View,I));
    REQUIRE(Second.Execute() && Second.Commit() && Second.Stats().Executed==1);
    const auto Bound = Second.Deliver(Mid);
    REQUIRE(Bound && *Second.Get<int>(Mid)==42 && Bound->Identity().Supplied());
    REQUIRE(Bound->Identity().Revision()==Computed->Identity().Revision());
    REQUIRE(Bound->Identity()!=Computed->Identity() && Second.Identity(View,1)!=Second.Identity(View,2));
    REQUIRE(*Second.Get<FValueIdentity>(Probe)==Bound->Identity());
    World.Reset();
    FRun Again(G,World);
    REQUIRE(Again.Bind(Src,100,9) && Again.Require(Mid) && Again.Execute() && Again.Commit());
    REQUIRE(Again.Identity(Mid)->Revision()==1 && Again.Identity(Mid)!=First.Identity(Mid));
    // A receiving graph sees the same bare number on every request.
    FInstance Receiver;
    const auto Consume = [&](const TDelivery<int>& Delivery,int Expected)
    {
        FRun Run(G,Receiver);
        REQUIRE(Run.BindDelivery(Src,Delivery) && Run.Require(Mid) && Run.Execute() && Run.Commit());
        REQUIRE(*Run.Get<int>(Mid)==Expected && Run.Stats().Executed==1);
    };
    Consume(*Computed,5);
    Consume(*Bound,43);
    Consume(*Again.Deliver(Mid),11);
}

void Attempts()
{
    FGraph G;
    const auto Prev = G.Input<int>("Previous"), Delta = G.Input<int>("Delta");
    const auto Next = G.Evolve("Evolution",Prev,[](int A,int B){ return A+B; },Delta);
    std::string Error;
    REQUIRE(G.Compile(Error));
    TTimeline<int> Clock, Other;
    REQUIRE(G.Evolves(Prev,Next) && !G.Evolves(Delta,Next));
    const TSample<int> Start{std::make_shared<const int>(40),100,5};
    REQUIRE(Clock.Reset(Start) && Other.Reset(Start));
    const auto Submit = [&](TTimeline<int>& Line,int Value,FRevision Version)
    {
        TTimeline<int>::FTicket Ticket;
        auto Run = Line.Begin(G,Prev);
        REQUIRE(Run.Bind(Delta,Version,Value) && Run.Require(Next) && Run.Execute());
        REQUIRE(Line.Stage(std::move(Run),Next,Version,Ticket));
        return Ticket;
    };
    const auto Old = Submit(Clock,1,101), Foreign = Submit(Other,1,101);
    REQUIRE(!Clock.Confirm(Foreign,6) && Clock.Cancel(Old));
    const auto Retry = Submit(Clock,2,102);
    REQUIRE(!Clock.Confirm(6) && !Clock.Confirm(Old,6) && !Clock.Cancel(Old));
    REQUIRE(!Clock.Confirm(Retry,7) && Clock.Pending() && Clock.Current().Version==100);
    REQUIRE(Clock.Confirm(Retry,6) && *Clock.Current().Value==42 && !Clock.Confirm(Retry,6));
    REQUIRE(Clock.Reset(Start));
    const auto Reborn = Submit(Clock,1,101);
    REQUIRE(!Clock.Confirm(Old,6) && Clock.Confirm(Reborn,6) && *Clock.Current().Value==41);
    REQUIRE(Other.Confirm(Foreign,6));
}

void HostGate(FTaskSystem& Tasks)
{
    // The driver consumes an explicit host value before declaring any passes.
    FGraph G;
    const auto Count = G.Input<int>("Count");
    const auto Visible = G.Map("Visible",[](int N){return N>0;},Count);
    int Recordings{};
    const auto Gate = G.Add<bool>("SelectPass",{Visible},[&](FContext& C)
    {
        const bool Needed = C.Read<bool>(0);
        if (Needed) ++Recordings;
        return C.Write(Needed);
    },1,EPolicy::Transient);
    FInstance World;
    std::string Error;
    REQUIRE(G.Compile(Error));
    FRun Forbidden(G,World);
    REQUIRE(Forbidden.Bind(Count,1,1) && Forbidden.Require(Visible) && Forbidden.Require(Gate));
    REQUIRE(!Forbidden.PrepareHost() && !Forbidden.Execute() && Recordings==0);
    for (int I : {0,1})
    {
        FRun Run(G,World);
        REQUIRE(Run.Bind(Count,FRevision(I),I) && Run.Request({Visible,0,{},EDeadline::Host}));
        REQUIRE(Run.Require(Gate) && ScheduleMixed(Run,Tasks));
        REQUIRE(Recordings==I && *Run.Get<bool>(Gate)==bool(I) && Run.Commit());
    }
}

void Temporal(FTaskSystem& Tasks)
{
    FGraph G;
    auto Prior = G.Input<int>("Prior");
    auto Impulse = G.Input<int>("Impulse");
    auto Step = G.Evolve("Advance",Prior,[](int A,int B){ return A+B; },Impulse);
    auto Display = G.Map("Display",[](int A){return A*2;},Step);
    std::string Error;
    REQUIRE(G.Compile(Error,{false}));
    TTimeline<int> Clock;
    TSample<int> Start{std::make_shared<const int>(6),15,8};
    REQUIRE(Clock.Reset(Start) && Clock.Confirm(8));
    auto Compute = [&](std::uint64_t At)
    {
        auto Run = Clock.Begin(G,Prior);
        REQUIRE(Run.BindSample<int>(Impulse,{std::make_shared<const int>(4),3,At},{At,0}));
        REQUIRE(Run.Request({Display,0,FSampleTime{9,0},EDeadline::Host}));
        return Run;
    };
    auto Past = Compute(8);
    auto Future = Compute(10);
    REQUIRE(!Past.Prepare() && !Future.Prepare());
    auto Stale = Compute(9);
    REQUIRE(Stale.Prepare() && Clock.Reset(Start) && !ScheduleCPU(Stale,Tasks));
    for (int Trial : {0,1})
    {
        auto Run = Compute(9);
        REQUIRE(ScheduleCPU(Run,Tasks) && *Run.Get<int>(Display)==20 && !Run.Commit());
        REQUIRE(!Clock.Stage(std::move(Run),Display,16));
        REQUIRE(Clock.Stage(std::move(Run),Step,16));
        REQUIRE(Clock.Current().Step==8 && !Clock.Confirm(10) && Clock.Pending());
        auto Duplicate = Clock.Begin(G,Prior);
        REQUIRE(!Duplicate.Prepare());
        if (!Trial) Clock.Cancel();
    }
    REQUIRE(Clock.Confirm(9) && *Clock.Current().Value==10 && Clock.Current().Version==16);
    FInstance Owner;
    Owner.Reset(8);
    FRun Tick(G,Owner), View(G,Owner);
    REQUIRE(Tick.AdvanceFrom(8) && Tick.BindSample(Prior,Start,{8,0}) && Tick.Bind(Impulse,2,4));
    REQUIRE(Tick.Request({Step,0,FSampleTime{9,0}}) && Tick.Execute());
    REQUIRE(View.Bind(Impulse,1,20) && View.Require(Impulse) && View.Execute() && View.Commit());
    REQUIRE(Tick.Commit() && Owner.Step()==9);
    FRun Bypass(G,Owner);
    REQUIRE(!Bypass.Bind(Step,3,88));
    FGraph Bad;
    auto Camera = Bad.Input<int>("Camera",true);
    Bad.Evolve("Invalid",Camera,[](int I){ return I; });
    REQUIRE(!Bad.Compile(Error));
}

void Deadlines(FTaskSystem& Tasks)
{
    FGraph G;
    int Calls = 0;
    auto Record = G.Add<int>({"Upload",1,EPolicy::Transient,16,ETransfer::Upload},{},
        [&](FContext& C){ ++Calls; return C.Write(1); });
    auto Bad = G.Add<int>("HostFailure",{},[](FContext&){return false;});
    std::string Error;
    REQUIRE(!G.Compile(Error,{false}) && !G.Compile(Error,{true,15}) && G.Compile(Error));
    FInstance World;
    for (int Mode : {0,1})
    {
        FRun R(G,World);
        REQUIRE(R.Require(Record) && R.Request({Bad,0,{},EDeadline::Host}) && R.Prepare());
        const auto Jobs = R.Plan();
        REQUIRE(Jobs.size()==2 && Jobs[0].Name=="HostFailure" && Jobs[1].Transfer==ETransfer::Upload);
        REQUIRE(!(Mode ? ScheduleMixed(R,Tasks) : R.Execute()));
        REQUIRE(!Calls && R.Error().find("HostFailure")!=std::string::npos);
    }
    std::puts("Compute.Graph evolution=exact display_commit=isolated host_before_upload=ok");
}

void Invalid(FTaskSystem& Tasks)
{
    std::string Error;
    FGraph G;
    FPort Source = G.Input<int>("Source");
    FInstance Other;
    FRun Uncompiled(G,Other);
    REQUIRE(!Uncompiled.Require(Source));
    FGraph Bad;
    auto Foreign = Bad.Add<int>("Unknown", {Source}, [](FContext&) {return false;});
    REQUIRE(!Foreign.IsValid() && !Bad.Compile(Error));
    FGraph Duplicate;
    Duplicate.Input<int>("A");
    Duplicate.Input<float>("A");
    REQUIRE(!Duplicate.Compile(Error));
    auto Broken = G.Add<int>("Broken", {Source}, [](FContext& C)
    {
        if (C.Read<int>(0) == 1) throw std::invalid_argument("aborted");
        if (C.Read<int>(0) == 2) return C.Write(2.f);
        if (C.Read<int>(0) == 3) return C.Write(3) && C.Write(3);
        return C.Write(C.Read<int>(0));
    });
    auto Tail = G.Add<int>({"Tail",1,EPolicy::Reusable,128},std::array<FPort,1>{Broken},
        [](FContext& C) {return C.Write(C.Read<int>(0)+1);});
    REQUIRE(G.Compile(Error));
    FInstance State;
    FRun Missing(G,State);
    REQUIRE(Missing.Require(Tail) && !Missing.Prepare() && !Missing.Stats().Executed);
    FRun Wrong(G,State);
    REQUIRE(!Wrong.Bind(Source,1,1.f) && !Wrong.Execute());
    FRun Budget(G,State,{3,127});
    REQUIRE(Budget.Bind(Source,1,0) && Budget.Require(Tail) && !Budget.Prepare() && !Budget.Stats().Tasks);
    FRun Future(G,State);
    TSample<int> Sampled{std::make_shared<const int>(7),99,10};
    REQUIRE(!Future.BindSample(Source,Sampled,{9,1}));
    FRun Late(G,State);
    REQUIRE(!Late.BindSample(Source,Sampled,{12,1}));
    for (int I : {1,2,3})
    {
        FRun Fail(G,State);
        REQUIRE(Fail.Bind(Source,I,I) && Fail.Require(Tail) && Fail.AdvanceFrom(0));
        REQUIRE(!ScheduleCPU(Fail,Tasks) && !Fail.Get<int>(Tail) && !Fail.Commit());
        REQUIRE(State.Step() == 0 && !Fail.Error().empty());
    }
    FRun First(G,State), Second(G,State);
    for (auto* Run : {&First,&Second})
    {
        REQUIRE(Run->BindSample(Source,Sampled,{12,2}) && Run->Require(Tail) && Run->AdvanceFrom(0));
        REQUIRE(ScheduleCPU(*Run,Tasks) && *Run->Get<int>(Tail)==8);
    }
    REQUIRE(First.Commit() && !Second.Commit() && State.Step() == 1);
    FRun Stale(G,State);
    REQUIRE(!Stale.AdvanceFrom(0));
    State.Reset(100);
    FRun Restore(G,State);
    REQUIRE(Restore.Bind(Source,3,4) && Restore.Require(Tail) && Restore.AdvanceFrom(100));
    REQUIRE(Restore.Execute() && Restore.Commit() && State.Step()==101);
}

class FStepFeature final : public IGameplayFeature
{
public:
    std::string_view GetName() const noexcept override { return "Integrate"; }
    bool RequiresFixedStep() const noexcept override { return true; }
    bool OnAttach(const FGameplayContext&) override
    {
        std::string Error;
        return Graph.Compile(Error);
    }
    void OnFixedTick(const FGameplayTickContext& Context) override
    {
        if (!Context.Clock || !Context.Tasks || !Confirm(Context.Clock->CompletedFixedSteps))
        { Context.Fail(); return; }
        const auto Step = Instance.Step();
        Pending.emplace(Graph,Instance);
        auto& Run = *Pending;
        if (!Run.Bind(Current,Step,Value) || !Run.Bind(Impulse,Step,Step==0 ? 5 : 0)
            || !Run.Require(Next) || !Run.AdvanceFrom(Step) || !ScheduleCPU(Run,*Context.Tasks))
            Context.Fail();
    }
    bool Confirm(std::uint64_t Step)
    {
        if (Pending)
        {
            auto Candidate = Pending->Get<int>(Next);
            if (!Candidate || Step != Instance.Step()+1 || !Pending->Commit()) return false;
            Value = *Candidate;
            Pending.reset();
        }
        return Step == Instance.Step();
    }
    int Value{};
private:
    FGraph Graph;
    FInstance Instance;
    std::optional<FRun> Pending;
    FPort Current = Graph.Input<int>("Current");
    FPort Impulse = Graph.Input<int>("Impulse");
    FPort Next = Graph.Add<int>("Step",{Current,Impulse},[](FContext& C)
    {
        return C.Write(C.Read<int>(0) + C.Read<int>(1) + 1);
    });
};

void World(FTaskSystem& Tasks)
{
    using FPolicy = TComposeGameplayPolicy<GameplayPolicyMixins::TFixedStep<60>>;
    TGameplayFramework<FPolicy> Game;
    auto* Feature = Game.AddFeature<FStepFeature>();
    REQUIRE(Feature && Game.Initialize());
    FGameplayFrameParams Frame;
    Frame.Tasks = &Tasks;
    Frame.FrameNumber = 2;
    Frame.DeltaTime = .05;
    Frame.bWaitTasksAtFrameEnd = false;
    Tasks.Advance(Frame.FrameNumber);
    REQUIRE(Game.Tick(Frame) == EGameplayTickResult::Pending);
    REQUIRE(!Game.WithCompletedTick([](auto&,const auto&) {}));
    REQUIRE(Game.FinishTick() == EGameplayTickResult::Success);
    const auto Steps = Game.GetClock().CompletedFixedSteps;
    int Published = -1;
    REQUIRE(Game.WithCompletedTick([&](auto&,const auto&)
    {
        if (Feature->Confirm(Steps)) Published = Feature->Value;
    }));
    REQUIRE(Steps == 3 && Published == 8);
    Game.Shutdown();
    std::printf("Compute.Graph fixed_steps=3 impulse_once=5 published=8\n");
}

class FGraphCases final : public FEngineBase
{
    int OnRun() override
    {
        auto& Tasks = TaskSystem();
        Tasks.Advance(1);
        Projections(Tasks);
        Columns(Tasks);
        Mixed(Tasks);
        Handoffs();
        CacheOrigins();
        Attempts();
        HostGate(Tasks);
        Temporal(Tasks);
        Deadlines(Tasks);
        Invalid(Tasks);
        World(Tasks);
        std::puts("Compute.Graph PASS");
        return 0;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FGraphCases)
