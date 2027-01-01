// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeWeather/Weather.h>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace WeatherCases
{
using namespace Maho::ComputeWeather;
namespace C = Maho::Compute;
using FPoint = Maho::ComputeSnow::FProbe;
constexpr FPoint Center{3,2}, East{4,2};
constexpr std::uint32_t Mid=17;
constexpr FView Front{0,1}, SideView{-.125f,.75f}, Moved{.125f,.75f};

inline void Check(bool Condition,const char* Message)
{
    if (!Condition) throw std::runtime_error(Message);
}

struct FFrame
{
    FCell Cell;
    float Wind{}, Tint{};
    FStem Stem;
    FColor Color;
    FView Camera;
    FProjection Projection;
};

inline FSample Step(const FPlan& Plan, FTimeline& Clock, FForcing Input, bool Cancel=false)
{
    const auto Before=Clock.Current();
    const auto Now=Before.Step+1;
    const C::TSample<FForcing> Events{std::make_shared<const FForcing>(std::move(Input)),Now,Now};
    std::shared_ptr<const FState> Discarded;
    for (;;)
    {
        auto Run=Clock.Begin(Plan.Graph,Plan.Previous);
        Check(Run.BindSample(Plan.Forcing,Events,{Now,0}) &&
              Run.Request({Plan.Next,0,C::FSampleTime{Now,0},C::EDeadline::Host}),"world binding");
        if (!Run.Execute()) throw std::runtime_error(Run.Error());
        const auto Candidate=Run.Get<FState>(Plan.Next);
        Check(Candidate && Candidate->Snow.Step==Now && Candidate->Water.Step==Now &&
              Run.Stats().Executed==1 && !Run.Explain(Plan.Probe) && !Run.Explain(Plan.Stem),"step demand");
        Check(Clock.Stage(std::move(Run),Plan.Next,Before.Version+1) &&
              Clock.Current().Value==Before.Value && !Clock.Confirm(Now+1),"premature publication");
        if (!Cancel)
        {
            Check(!Discarded || *Candidate==*Discarded,"retry drift");
            Check(Clock.Confirm(Now) && Clock.Confirm(Now) && Clock.Current().Value==Candidate,"publication");
            return Clock.Current();
        }
        Discarded=Candidate;
        Clock.Cancel();
        Check(Clock.Current().Value==Before.Value && !Clock.Pending() && !Clock.Confirm(Now),"cancelled step");
        Cancel=false;
    }
}

inline FCell Query(const FPlan& Plan,const FSample& State,FPoint Point)
{
    C::FInstance Reader;
    C::FRun Run(Plan.Graph,Reader);
    Check(Run.BindSample(Plan.Previous,State,{State.Step,0}) && Run.Bind(Plan.Point,1,Point) &&
          Run.Request({Plan.Probe,0,C::FSampleTime{State.Step,0},C::EDeadline::Host}) && Run.Execute() &&
          Run.Stats().Executed==1 && !Run.Explain(Plan.Color) && !Run.Explain(Plan.Projection,1) &&
          !Run.Explain(Plan.Next),"headless query");
    return *Run.Get<FCell>(Plan.Probe);
}

struct FPair
{
    std::array<FFrame,2> Frames;
    std::shared_ptr<const FStem> Stem;
    std::shared_ptr<const FColor> Color;
    std::shared_ptr<const FProjection> Main;
};

inline FPair Views(const FPlan& Plan,C::FInstance& Readers,const FSample& Sample,
                   FPoint Point,float Wind,float Tint,FView Other,unsigned Expected,bool Reverse=false)
{
    C::FRun Run(Plan.Graph,Readers);
    // The sample uses exactly representable quarter- and eighth-unit fixture inputs.
    Check(Run.BindSample(Plan.Previous,Sample,{Sample.Step,0}) &&
          Run.Bind(Plan.Point,1u+Point.X+7u*Point.Y,Point) &&
          Run.Bind(Plan.Wind,Wind==.0625f?1:2,Wind) && Run.Bind(Plan.Tint,Tint==.25f?1:2,Tint) &&
          Run.Bind(Plan.Camera,1,Front,11) && Run.Bind(Plan.Camera,Other.Shift<0?1:2,Other,12) &&
          Run.Require(Plan.Projection,Reverse?12:11) && Run.Require(Plan.Color) &&
          Run.Require(Plan.Projection,Reverse?11:12),"views binding");
    if (!Run.Execute()) throw std::runtime_error(Run.Error());
    Check(Run.Stats().Executed==Expected && Run.Stats().Reused==5-Expected &&
          !Run.Explain(Plan.Next) && Run.ActualStep(Plan.Projection,11)==Sample.Step,"wrong recomputation");
    const auto Stem=Run.Get<FStem>(Plan.Stem);
    const auto Color=Run.Get<FColor>(Plan.Color);
    const auto Main=Run.Get<FProjection>(Plan.Projection,11);
    const auto Second=Run.Get<FProjection>(Plan.Projection,12);
    const auto Cell=Run.Get<FCell>(Plan.Probe);
    Check(Stem && Color && Main && Second && Cell && *Cell==Query(Plan,Sample,Point),"inconsistent sample");
    const auto W=Sample.Value->Water.Cells[Point.Y*7+Point.X];
    const auto S=Sample.Value->Snow.Cells[Point.Y*7+Point.X];
    Check(Stem->Lift==.5f*S.Depth+.25f*W.Height &&
          Stem->Lean==(Wind+W.Velocity)*(1.f-.5f*S.Compaction),"host kernel response");
    Check((*Color)[0]==.125f+.5f*S.Compaction && (*Color)[1]==Tint+S.Depth &&
          (*Color)[2]==.5f+W.Height,"surface response");
    Check(Main->Root==0 && Main->Tip==Stem->Lean && Second->Root==Other.Shift &&
          Second->Tip==Other.Shift+Other.Scale*Stem->Lean && Main->Z==Second->Z &&
          Main->Z==.5f+Stem->Lift && Run.Commit(),"camera projection");
    FPair Out;
    Out.Frames[0]={*Cell,Wind,Tint,*Stem,*Color,Front,*Main};
    Out.Frames[1]={*Cell,Wind,Tint,*Stem,*Color,Other,*Second};
    Out.Stem=Stem;
    Out.Color=Color;
    Out.Main=Main;
    return Out;
}

inline std::array<FFrame,3> SampleGrids(const FPlan& Plan)
{
    // Bi-affine reference patch. The same physical extent is represented
    // independently at each source resolution. No solver step is fabricated.
    const auto Ground=[](float U,float V)
    {
        return FCell{U*.125f,V*.5f,.125f+U*V*.125f,(U-V)*.125f};
    };
    const auto Make=[&](unsigned W,unsigned H,unsigned X,unsigned Y)
    {
        FState S{Maho::ComputeSnow::MakeField(W,H,6.f/float(W-1),{.25f,0}),
                 Maho::ComputeField::MakeField(X,Y)};
        for (unsigned J=0;J<H;++J)
        for (unsigned I=0;I<W;++I)
        {
            const auto Cell=Ground(float(I)/float(W-1),float(J)/float(H-1));
            S.Snow.Cells[J*W+I]={Cell.Depth,Cell.Packing};
        }
        for (unsigned J=0;J<Y;++J)
        for (unsigned I=0;I<X;++I)
        {
            const auto Cell=Ground(float(I)/float(X-1),float(J)/float(Y-1));
            S.Water.Cells[J*X+I]={Cell.Wave,Cell.Velocity};
        }
        return S;
    };
    auto Mixed=Make(7,5,13,9);
    const auto Fine=Make(25,17,25,17);
    FCell Test{};
    for (unsigned J=0;J<=16;++J)
    for (unsigned I=0;I<=32;++I)
    {
        const float U=float(I)/32.f,V=float(J)/16.f;
        const auto Expected=Ground(U,V);
        const auto Near=[](float A,float B){return std::abs(A-B)<1.e-6f;};
        for (const auto* Source:std::array<const FState*,2>{&Mixed,&Fine})
        {
            Check(SampleAt(*Source,U,V,Test) && Near(Test.Velocity,Expected.Velocity) &&
                Near(Test.Packing,Expected.Packing) && Near(Test.Depth,Expected.Depth) &&
                Near(Test.Wave,Expected.Wave),"resolution dependent sampling");
        }
    }
    const auto Original=Test;
    Check(!SampleAt(Mixed,-.01f,0,Test) && !SampleAt(Mixed,0,1.01f,Test) && Test==Original,"outside patch");
    ++Mixed.Water.Step;
    Check(!SampleAt(Mixed,0,0,Test) && Test==Original,"mixed time accepted");
    --Mixed.Water.Step;
    std::array<FFrame,3> Frames{};
    for (unsigned I=0;I<Frames.size();++I)
    {
        FCell Cell;
        Check(SampleAt(Mixed,.125f+.375f*I,.75f-.25f*I,Cell),"reed sample");
        C::FInstance Reader;
        C::FRun Run(Plan.Graph,Reader);
        Check(Run.Bind(Plan.Probe,1,Cell) && Run.Bind(Plan.Wind,1,.125f) && Run.Bind(Plan.Tint,1,.25f) &&
            Run.Bind(Plan.Camera,1,Front,11) && Run.Require(Plan.Projection,11) && Run.Require(Plan.Color) &&
            Run.Execute() && Run.Stats().Executed==3 && !Run.Explain(Plan.Previous),"mixed sample demand");
        Frames[I]={Cell,.125f,.25f,*Run.Get<FStem>(Plan.Stem),*Run.Get<FColor>(Plan.Color),
            Front,*Run.Get<FProjection>(Plan.Projection,11)};
    }
    return Frames;
}

inline std::vector<FFrame> Exercise(const FPlan& Plan)
{
    FTimeline Clock;
    Check(Clock.Reset(Create(7,5,.25f)),"start");
    const auto Loose=Step(Plan,Clock,{{1,0,{}},{}});
    const FForcing Stomp{{2,0,{{1,3.f,2.f,.75f,.75f,1.f}}},{}};
    const auto Pressed=Step(Plan,Clock,Stomp,true);
    Check(Pressed.Value->Snow.LastFoot==1 && Pressed.Value->Water.Cells[Mid].Height==.125f &&
          Pressed.Value->Snow.Cells[Mid].Depth==.125f,"one pressure impulse");
    FState NoContact;
    Check(Advance(*Loose.Value,{{2,0,{}},{}},NoContact) && NoContact.Water.Cells==Loose.Value->Water.Cells &&
          NoContact.Snow.Cells==Loose.Value->Snow.Cells,"quiet control changed");
    for (std::size_t I=0; I<35; ++I)
        if (I!=Mid) Check(Loose.Value->Snow.Cells[I]==Pressed.Value->Snow.Cells[I] &&
                          Loose.Value->Water.Cells[I]==Pressed.Value->Water.Cells[I],"immediate impact radius");

    auto Wrong=Stomp;
    Wrong.Tracks.Step=3;
    FState Guard=*Loose.Value;
    Check(!Advance(*Pressed.Value,Wrong,Guard) && Guard==*Loose.Value,"duplicate foot accepted");
    Wrong={{3,0,{}},{{3,7,0,.5f}}};
    Check(!Advance(*Pressed.Value,Wrong,Guard) && Guard==*Loose.Value,"off-grid rain accepted");
    const auto Ripple=Step(Plan,Clock,{{3,0,{}},{}});
    const auto Adjacent=Query(Plan,Ripple,East);
    Check(Adjacent.Wave==.125f*.125f*.96875f && Adjacent.Velocity==Adjacent.Wave &&
          Adjacent.Depth==.25f && !Adjacent.Packing && Ripple.Value->Water.Cells[Mid+2].Height==0 &&
          Ripple.Value->Water.Cells[Mid].Height==.125f+.0625f*.96875f,"one-cell wave propagation");
    const auto Rain=Step(Plan,Clock,{{4,0,{}},{{4,3,2,-.125f}}});
    FState Dry;
    Check(Advance(*Ripple.Value,{{4,0,{}},{}},Dry) && Dry.Snow==Rain.Value->Snow,"rain disturbed packing");
    for (std::size_t I=0; I<35; ++I)
        if (I!=Mid) Check(Dry.Water.Cells[I]==Rain.Value->Water.Cells[I],"rain affected a remote cell");
    Check(Rain.Value->Water.Cells[Mid].Velocity==Dry.Water.Cells[Mid].Velocity-.125f,"rain impulse");

    C::FInstance Readers;
    const auto A=Views(Plan,Readers,Loose,Center,.0625f,.25f,SideView,5);
    const auto B=Views(Plan,Readers,Pressed,Center,.0625f,.25f,SideView,5);
    const auto Reverse=Views(Plan,Readers,Pressed,Center,.0625f,.25f,SideView,0,true);
    const auto Camera=Views(Plan,Readers,Pressed,Center,.0625f,.25f,Moved,1);
    const auto Gust=Views(Plan,Readers,Pressed,Center,.375f,.25f,Moved,3);
    const auto Tint=Views(Plan,Readers,Pressed,Center,.375f,.125f,Moved,1);
    Check(Reverse.Main==B.Main && Camera.Main==B.Main && Camera.Stem==B.Stem &&
          Gust.Stem!=Camera.Stem && Gust.Color==Camera.Color && Tint.Stem==Gust.Stem &&
          Tint.Main==Gust.Main && Tint.Color!=Gust.Color,"shared result identity");
    const auto Far=Views(Plan,Readers,Ripple,East,.0625f,.25f,SideView,5);
    const FSample Counterfactual{std::make_shared<const FState>(Dry),100,Rain.Step};
    const auto DryView=Views(Plan,Readers,Counterfactual,Center,.0625f,.25f,SideView,5);
    const auto RainView=Views(Plan,Readers,Rain,Center,.0625f,.25f,SideView,5);
    const auto Old=Views(Plan,Readers,Loose,Center,.0625f,.25f,SideView,5);
    Check(Clock.Current().Value==Rain.Value && *Old.Stem==*A.Stem && *Old.Color==*A.Color,"replay moved world");

    C::FRun Late(Plan.Graph,Readers);
    Check(!Late.BindSample(Plan.Previous,Loose,{4,0}),"stale state accepted");
    C::FRun Excess(Plan.Graph,Readers);
    Check(Excess.BindSample(Plan.Previous,Loose,{1,0}) && Excess.Bind(Plan.Point,18,Center) &&
          Excess.Bind(Plan.Wind,3,10.f) && Excess.Require(Plan.Stem) && !Excess.Execute(),"bounds violation");
    const auto Mixed=SampleGrids(Plan);
    return {A.Frames[0],B.Frames[0],B.Frames[1],Camera.Frames[1],Gust.Frames[0],
            Tint.Frames[0],Far.Frames[0],DryView.Frames[0],RainView.Frames[0],Old.Frames[0],
            Mixed[0],Mixed[1],Mixed[2]};
}
} // namespace WeatherCases
