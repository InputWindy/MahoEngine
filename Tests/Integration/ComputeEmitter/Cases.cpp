// Copyright (c) 2026 Maho Engine contributors.
#include "Recording.h"
#include <cstdio>
#include <string>

namespace Example
{
using namespace Maho::Compute;

void Boundaries()
{
    static_assert(Rate.At(0)==1u && Rate.At(1)==2u && Rate.At(UINT64_MAX)==2u);
    static_assert(!FBirthRate{1,0}.At(0) && FBirthRate{UINT32_MAX,1}.At(UINT64_MAX)==UINT32_MAX);
    constexpr FBirthRate Sparse{2,5};
    static_assert(Sparse.At(0)==0u && Sparse.At(2)==1u && Sparse.At(4)==1u);
    FState State;
    const auto Keep=[](FIdentity,auto&,const auto&){return EResponse::Keep;};
    const auto At=State.Ticket(1);
    const std::array<FSource,2> Input{{{1,3,0},{1,7,2}}};
    unsigned Calls=0;
    const auto Measure=[&](const FSource& E){ ++Calls; return E.Count; };
    Check(State.Advance(Schedule,At,Input,Measure,Spawn,Keep,State) &&
          State.Rows().Size()==2 && Calls==2,"variable count");
    const auto First=State.Rows().Keys().front();
    const std::array<FSource,1> Late{{{1,1,3}}};
    Check(State.Advance(Schedule,At,Late,Measure,Spawn,Keep,State) &&
          State.Advance(Schedule,At,Input,Measure,Spawn,Keep,State) &&
          Calls==3 && State.Rows().Size()==5 && State.Rows().Find(First)==std::size_t{3},"recounted late input");
    const auto Saved=State;
    const std::array<FSource,1> TooMany{{{1,9,4}}};
    Check(!State.Advance(Schedule,At,TooMany,Count,Spawn,Keep,State) &&
          !State.Advance(Schedule,At,TooMany,[](const auto&){return -1;},Spawn,Keep,State) &&
          !State.Advance(Schedule,At,TooMany,[](const auto&){return UINT64_MAX;},Spawn,Keep,State) &&
          !State.Advance(Schedule,At,{},Spawn,Keep,State) && State==Saved,"count overflow or mode change");
    FDraws Tiny(1);
    Check(Tiny.Append(First,{3,4,EKind::Splash}),"draw fixture");
    const auto Old=Tiny;
    Check(!Project(State,0,Tiny) && Tiny==Old,"projection overflow published partial output");
    Check(!ProjectRows(State.Rows(),Tiny,[](FIdentity,const auto&,auto&){return EResponse::Reject;}) &&
          Tiny==Old,"projection rejection published output");
    FState Empty;
    Check(Empty.Advance({1,1,UINT32_MAX,UINT32_MAX},At,std::span(Input).first(1),Count,Spawn,Keep,Empty)
          && !Empty.Rows().Size(),"zero burst reserved worst-case storage");
}

void Corrections()
{
    FState First,Second;
    Check(Advance(First,First.Ticket(1),Script[0],First),"correction fixture");
    Check(Advance(First,First.Ticket(2),Script[1],Second),"normal update");
    auto Corrected=Script[1];
    Corrected.Wind=4;
    const auto Saved=Second;
    Check(!Advance(Second,Second.Ticket(2),Corrected,Second) && Second==Saved,
          "same-step wind correction silently ignored");
    Check(Advance(Second,Second.Ticket(2),Script[1],Second) && Second==Saved,
          "identical drive retry rejected");
    Check(Advance(First,First.Ticket(2),Corrected,Second) && Second.Pending().size()==2 &&
          Second.Pending()[0].X==Saved.Pending()[0].X+3 &&
          Second.Rows().Column<0>()[0]==Saved.Rows().Column<0>()[0]+3,
          "rollback did not correct wind and deferred contacts");

    const auto Emit=[](std::uint32_t N)
    {
        return [N](FIdentity,FColumns::FRow&,const auto& Send)
        {
            // Repeated and descending keys exercise both deferred paths.
            for (auto Seq:{4u,4u,1u})
                if (!Send(FSource{3,Seq,Seq==4 ? 0u : N})) return EResponse::Reject;
            return EResponse::Retire;
        };
    };
    const auto Previous=First;
    Check(!First.Advance(Schedule,First.Ticket(2),{},Count,Spawn,Emit(4),First) &&
          First==Previous && First.Pending().empty(),"invalid child poisoned confirmed history");
    unsigned Calls=0;
    auto Measure=[&](const FSource& E){++Calls;return E.Count;};
    Check(First.Advance(Schedule,First.Ticket(2),{},Measure,Spawn,Emit(2),First) &&
          First.Pending().size()==2 && Calls==2,"retry or child deduplication");
    const auto Keep=[](FIdentity,auto&,const auto&){return EResponse::Keep;};
    const std::array<FSource,1> Late{{{2,90,1}}};
    Check(First.Advance(Schedule,First.Ticket(2),Late,Measure,Spawn,Keep,First) && Calls==3,
          "same-step insertion recounted pending children");
    const std::array<FSource,2> Extra{{{3,3,1},First.Pending().front()}};
    Check(First.Advance(Schedule,First.Ticket(3),Extra,Measure,Spawn,Keep,First) &&
          Calls==4 && First.Rows().Size()==4 && First.Pending().empty(),
          "child count lost or recomputed on mixed delivery");
}

using FHistory=std::array<FState,Script.size()>;

FHistory Live()
{
    FGraph Graph;
    const auto Prior=Graph.Input<FState>("Previous state");
    const auto Drive=Graph.Input<FDrive>("External input");
    const auto Camera=Graph.Input<int>("Origin",true);
    const auto State=Graph.Evolve("Emit and integrate",Prior,[](const FState& Old,const FDrive& Input)
    {
        FState Result;
        Check(Advance(Old,Old.Ticket(Input.Step),Input,Result),"transition failed");
        return Result;
    },Drive);
    const auto View=Graph.Add<FDraws>("Project",{State,Camera},[](FContext& C)
    {
        FDraws Draws(Schedule.Capacity);
        return Project(C.Read<FState>(0),C.Read<int>(1),Draws) && C.Write(std::move(Draws));
    });
    std::string Error;
    Check(Graph.Compile(Error,{false}),"graph compile");
    TTimeline<FState> Clock;
    Check(Clock.Reset({std::make_shared<const FState>(),1,0}),"world reset");
    constexpr std::array<std::size_t,6> Sizes{3,3,5,4,2,0};
    FHistory Confirmed;
    for (std::size_t I=0; I<Script.size(); ++I)
    {
        const auto& Input=Script[I];
        const bool Draw=Input.Step==3;
        const auto Attempt=[&]()
        {
            auto Run=Clock.Begin(Graph,Prior);
            Check(Run.BindSample<FDrive>(Drive,{std::make_shared<const FDrive>(Input),Input.Step,Input.Step},
                                         {Input.Step,0}) && Run.Require(State),"bind input");
            if (Draw)
            {
                for (const auto V:{2u,1u})
                    Check(Run.Bind(Camera,1,V==2 ? 8:0,V) && Run.Require(View,V),"bind view");
            }
            Check(Run.Execute() && Run.Stats().Executed==(Draw?3u:1u),"shared simulation");
            if (Draw)
            {
                const auto Full=Run.Get<FDraws>(View,1), Cropped=Run.Get<FDraws>(View,2);
                Check(Full && Cropped && Full->Size()==5 && Cropped->Size()==3 &&
                      Full->Keys().back()==Cropped->Keys().back(),"view compaction changed identity");
            }
            const auto Candidate=Run.Get<FState>(State);
            Check(Candidate && Candidate->Rows().Size()==Sizes[I] &&
                  Candidate->Pending().size()==(Input.Step==2?2u:0u),"birth, death or child count");
            Check(Clock.Stage(std::move(Run),State,Input.Step+1),"candidate stage");
            return Candidate;
        };
        const auto Produced=Attempt();
        if (Input.Step==2)
        {
            Clock.Cancel();
            Check(Clock.Current().Step==1 && Clock.Current().Value->Pending().empty() &&
                  *Attempt()==*Produced,"cancelled impact was consumed");
        }
        Check(Clock.Confirm(Input.Step),"confirmed step");
        Confirmed[I]=*Clock.Current().Value;
    }
    return Confirmed;
}

void Offline(const FHistory& LiveStates)
{
    const auto Prefix=std::span(Script).first(2);
    const auto Id=Identify(Prefix);
    const FSample Completed{std::make_shared<const FState>(LiveStates[1]),Id,2};
    FBytes Bytes;
    Check(Encode(Prefix,Completed,Bytes),"encode replay");
    const auto Read=Decode(Bytes);
    Check(Read.Value && Read.Version==Id && Read.Step==2 && *Read.Value==LiveStates[1] &&
          Read.Value->Pending().size()==2,"recreate deferred state");
    auto Wrong=Completed;
    Wrong.Value=std::make_shared<const FState>(LiveStates[0]);
    Check(!Encode(Prefix,Wrong,Bytes),"accepted mismatched confirmed state");
    auto Changed=Script;
    Changed[1].Wind=4;
    Check(!Encode(std::span(Changed).first(2),Completed,Bytes),"accepted incorrect drive");
    auto Bad=Bytes;
    Bad.back()^=std::byte{1};
    Check(!Decode(Bad).Value,"corrupt replay");
    Bad.pop_back();
    Check(!Decode(Bad).Value,"truncated replay");
    for (auto Offset:{4u,8u,12u,16u,20u,24u,28u,32u,36u,40u,44u})
    {
        Bad=Bytes;
        Bad[Offset]^=std::byte{1};
        Bad.resize(Bad.size()-8);
        Maho::FAssetBinaryWriter Writer(Bad);
        Writer.WriteU64(Maho::ComputeAssetHash64(Bad.data(),Bad.size()));
        Check(!Decode(Bad).Value,"accepted incompatible format or discontinuous inputs");
    }
    FState State=*Read.Value;
    const std::array<FDrive,2> Gap{Script[2],Script[4]};
    const std::span<const FDrive> Records(Gap);
    Check(!ReplaySteps(State,Records,1,Advance,State) &&
          !ReplaySteps(State,Records,MaxSteps,Advance,State) && State==LiveStates[1],"partial replay committed");
    for (std::size_t I=2; I<Script.size(); ++I)
        Check(Advance(State,State.Ticket(Script[I].Step),Script[I],State) &&
              State==LiveStates[I],"continuation diverged");
}
} // namespace Example

int main() try
{
    Example::Boundaries();
    Example::Corrections();
    Example::Offline(Example::Live());
    std::puts("Compute.Emitter steps=6 rows=3/3/5/4/2/0 pending=2 cancelled=1 views=2 reload=2 continued=4");
    return 0;
}
catch (const std::exception& E)
{
    std::fprintf(stderr,"Compute.Emitter failed: %s\n",E.what());
    return 1;
}
