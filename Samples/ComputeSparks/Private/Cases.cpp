#include <ComputeSparks/SparkGraph.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace Maho::ComputeSparks;
using namespace Maho::Compute;
using FClock=std::chrono::steady_clock;
using FUs=std::chrono::duration<double,std::micro>;

void Check(bool Condition,const char* Message)
{
    if (!Condition) throw std::runtime_error(Message);
}

constexpr FCamera Front{{1,0,0},{0,1,0}};
constexpr FCamera Side{{0,1,0},{0,0,1}};
constexpr FSize Disc{.08f,.08f}, Ribbon{.025f,.22f};
constexpr std::array<FViewKey,2> Views{13,29};
constexpr std::size_t FullCount=3456;

FWindow Full(std::uint64_t Step)
{
    FWindow W{Step,{}};
    W.Sources.reserve(432);
    for (std::uint64_t Age=0; Age<18; ++Age)
        for (std::uint64_t Index=0; Index<24; ++Index)
        {
            const float X=static_cast<float>(Index)*.15f;
            const float Y=static_cast<float>(Age)*.11f;
            W.Sources.push_back({Step-Age,Index,71*Index+Step-Age,{X,Y,1.f},
                Index%2==0 ? FVector{0,0,1}:FVector{.6f,.8f,0},.3f+X});
        }
    return W;
}

struct FInputs
{
    std::shared_ptr<const FRecipe> Recipe=std::make_shared<const FRecipe>();
    std::shared_ptr<const FWindow> Window;
    std::array<FCamera,2> Cameras{Front,Side};
    FSize DiscDimensions{Disc}, RibbonDimensions{Ribbon};
    FRevision Rules{1}, Events{1}, DiscRevision{1}, RibbonRevision{1};
    std::array<FRevision,2> Poses{1,1};
    bool ShowDiscs{true}, ShowRibbons{true};
};

struct FOutput
{
    std::shared_ptr<const FDataSet> Rows;
    std::array<std::shared_ptr<const FBatch>,2> Discs{}, Ribbons{};
    FRunStats Stats{};
};

FOutput Direct(const FInputs& In)
{
    FOutput Result;
    auto Data=std::make_shared<FDataSet>();
    Check(Evaluate(*In.Recipe,*In.Window,*Data),"direct evaluation");
    Result.Rows=Data;
    for (std::size_t I=0; I<Views.size(); ++I)
    {
        if (In.ShowDiscs)
        {
            auto Batch=std::make_shared<FBatch>();
            Check(FaceCamera(*Data,In.Cameras[I],In.DiscDimensions,*Batch),"direct facing");
            Result.Discs[I]=std::move(Batch);
        }
        if (In.ShowRibbons)
        {
            auto Batch=std::make_shared<FBatch>();
            Check(FollowVelocity(*Data,In.Cameras[I],In.RibbonDimensions,*Batch),"direct velocity");
            Result.Ribbons[I]=std::move(Batch);
        }
    }
    return Result;
}

bool Dispatch(const FSparkGraph& G,FInstance& State,const FInputs& In,FOutput& Out,bool Publish=true)
{
    FRun Run(G.Plan,State);
    if (!Run.BindShared(G.Recipe,In.Rules,In.Recipe) ||
        !Run.BindShared(G.Window,In.Events,In.Window) ||
        !Run.Require(G.Rows)) return false;
    if (In.ShowDiscs && !Run.Bind(G.DiscSize,In.DiscRevision,In.DiscDimensions)) return false;
    if (In.ShowRibbons && !Run.Bind(G.RibbonSize,In.RibbonRevision,In.RibbonDimensions)) return false;
    if (In.ShowDiscs || In.ShowRibbons)
        for (std::size_t I=0; I<Views.size(); ++I)
        {
            const auto View=Views[I];
            if (!Run.Bind(G.Camera,In.Poses[I],In.Cameras[I],View) ||
                (In.ShowRibbons && !Run.Require(G.Ribbons,View)) ||
                (In.ShowDiscs && !Run.Require(G.Discs,View))) return false;
        }
    if (!Run.Execute()) return false;
    FOutput Pending;
    Pending.Rows=Run.Get<FDataSet>(G.Rows);
    if (!Pending.Rows) return false;
    for (std::size_t I=0; I<Views.size(); ++I)
    {
        if (In.ShowDiscs && !(Pending.Discs[I]=Run.Get<FBatch>(G.Discs,Views[I]))) return false;
        if (In.ShowRibbons && !(Pending.Ribbons[I]=Run.Get<FBatch>(G.Ribbons,Views[I]))) return false;
    }
    Pending.Stats=Run.Stats();
    if (Publish)
    {
        if (!Run.Commit()) return false;
    }
    else Run.Cancel();
    Out=std::move(Pending);
    return true;
}

template<class T>
bool Same(const std::shared_ptr<const T>& A,const std::shared_ptr<const T>& B)
{
    return A==B || (A && B && *A==*B);
}

void Compare(const FOutput& A,const FOutput& B)
{
    Check(A.Rows && Same(A.Rows,B.Rows),"column mismatch");
    for (std::size_t I=0; I<Views.size(); ++I)
    {
        Check(Same(A.Discs[I],B.Discs[I]),"disc mismatch");
        Check(Same(A.Ribbons[I],B.Ribbons[I]),"ribbon mismatch");
    }
}

bool Near(float A,float B) { return std::abs(A-B)<2.e-5f; }

void AnalyticCases()
{
    FRecipe Recipe;
    Recipe.LowSpeed=Recipe.HighSpeed=6.f;
    Recipe.ApertureDegrees=0.f;
    Recipe.Acceleration={0,0,-10.f};
    FWindow Window{90,{{81,0,5,{1,2,3},{0,0,1},2.f}}};
    FDataSet Data;
    Check(Evaluate(Recipe,Window,Data) && Data.Keys().size()==8,"analytic midpoint");
    const auto P=Data.Column<Centers>()[0];
    const auto V=Data.Column<Velocities>()[0];
    Check(P.X==1 && P.Y==2 && Near(P.Z,3.55f) && V.X==0 && V.Y==0 && Near(V.Z,5.f),"ballistic trajectory");
    Check(Data.Column<Lights>()[0]==FLight{2,4,10,.6f},"midpoint HDR and opacity");
    Window.Now=84;
    Check(Evaluate(Recipe,Window,Data) && Near(Data.Column<Lights>()[0].R,14.f/3.f) &&
          Near(Data.Column<Lights>()[0].A,13.f/15.f),"linear light ramp");
    Window.Now=81;
    Check(Evaluate(Recipe,Window,Data) && Data.Column<Centers>()[0]==Window.Sources[0].Center &&
          Data.Column<Lights>()[0]==FLight{6,14,24,1},"birth");
    FBatch Fallback;
    Check(FollowVelocity(Data,Front,Ribbon,Fallback) && Near(Fallback[0].Corners[0].X,1.f-.0125f) &&
          Near(Fallback[0].Corners[0].Y,2.f-.11f),"view-axis fallback");
    Window.Now=98;
    Check(Evaluate(Recipe,Window,Data) && Data.Keys().size()==8 && Data.Column<Lights>()[0].A>0.f,"last live step");
    Window.Now=99;
    Check(Evaluate(Recipe,Window,Data) && Data.Keys().empty(),"exclusive end");
    Window.Now=std::numeric_limits<std::uint64_t>::max();
    Window.Sources[0].Step=Window.Now-17;
    Check(Evaluate(Recipe,Window,Data) && Data.Keys().size()==8,"step arithmetic overflow");

    Recipe=FRecipe{};
    Window=Full(100);
    Check(Evaluate(Recipe,Window,Data) && Data.Keys().size()==FullCount,"peak capacity");
    const float Cos=std::cos(Recipe.ApertureDegrees*std::numbers::pi_v<float>/180.f);
    for (std::size_t I=0; I<Data.Keys().size(); ++I)
    {
        const auto& Key=Data.Keys()[I];
        const auto Age=Window.Now-Key.Step;
        const auto& Source=Window.Sources[static_cast<std::size_t>(Age*24+Key.Sequence)];
        const auto Axis=Source.Axis;
        const auto Current=Data.Column<Velocities>()[I];
        const float Time=static_cast<float>(Age)/90.f;
        const FVector Initial{Current.X-.3f*Time,Current.Y+.2f*Time,Current.Z+9.8f*Time};
        const float Speed=std::sqrt(Initial.X*Initial.X+Initial.Y*Initial.Y+Initial.Z*Initial.Z);
        Check(Speed>=Recipe.LowSpeed-1.e-5f && Speed<=Recipe.HighSpeed+1.e-5f &&
              (Initial.X*Axis.X+Initial.Y*Axis.Y+Initial.Z*Axis.Z)>=Speed*Cos-1.e-5f,"cone sample");
        Check(Key.Ordinal==I%8 && Key.Sequence==(I/8)%24 && Key.Step==83+I/192,"stable identity");
    }
    auto Reordered=Window;
    std::reverse(Reordered.Sources.begin(),Reordered.Sources.end());
    FDataSet Again;
    Check(Evaluate(Recipe,Reordered,Again) && Again==Data,"source reordering");
    ++Reordered.Sources[0].Seed;
    Check(Evaluate(Recipe,Reordered,Again) && Again.Keys()==Data.Keys() && Again.Column<Velocities>()!=Data.Column<Velocities>(),
          "seed change");
}

void RejectionCases()
{
    const auto Max=std::numeric_limits<float>::max();
    const auto NaN=std::numeric_limits<float>::quiet_NaN();
    const auto MaxInt=std::numeric_limits<std::uint32_t>::max();
    const FRecipe Default;
    FWindow W{11,{{10,3,19,{0,0,1},{1,0,0},1.f}}};
    FDataSet D;
    Check(Evaluate(Default,W,D),"rejection baseline");
    const auto Before=D;
    auto Reject=[&](const FRecipe& R,const FWindow& Input)
    {
        Check(!Evaluate(R,Input,D) && D==Before,"invalid source or recipe accepted");
    };
    auto Bad=Default;
    --Bad.Capacity;
    Reject(Bad,W);
    Bad=Default;
    Bad.RaysPerSource=MaxInt;
    Bad.Steps=MaxInt;
    Reject(Bad,W);
    Bad=Default;
    Bad.Frequency=0;
    Reject(Bad,W);
    Bad=Default;
    Bad.Ramp[1].Fraction=0.f;
    Reject(Bad,W);
    Bad=Default;
    Bad.Ramp[1].Light.A=1.1f;
    Reject(Bad,W);
    Bad=Default;
    Bad.Acceleration.Y=NaN;
    Reject(Bad,W);
    auto Invalid=W;
    Invalid.Sources.push_back(W.Sources.front());
    Check(Evaluate(Default,Invalid,D) && D==Before,"redelivery changed births");
    ++Invalid.Sources.back().Seed;
    Reject(Default,Invalid);
    Invalid=W;
    Invalid.Sources[0].Axis.Z=.1f;
    Reject(Default,Invalid);
    Invalid=W;
    Invalid.Sources[0].Radiance=Max;
    Reject(Default,Invalid);
    Invalid=W;
    Invalid.Sources[0].Center.X=NaN;
    Reject(Default,Invalid);
    Invalid=W;
    Invalid.Sources[0].Step=W.Now+1;
    Reject(Default,Invalid);
    Invalid=W;
    for (std::uint64_t I=0; I<24; ++I)
        Invalid.Sources.push_back({10,200+I,1});
    Reject(Default,Invalid);
    Invalid=Full(90);
    Invalid.Sources.push_back({90,999,1});
    Reject(Default,Invalid);

    FBatch Out;
    Check(FaceCamera(D,Front,Disc,Out),"valid expansion");
    const auto Saved=Out;
    Check(!FaceCamera(D,{Front.Up,Front.Up},Disc,Out) && Out==Saved,"parallel camera axes");
    Check(!FollowVelocity(D,Side,{NaN,.1f},Out) && Out==Saved,"bad size");
    FDataSet InvalidRows(1);
    Check(InvalidRows.Append({1,1,1,1},{FVector{},FVector{0,NaN,0},FLight{}}),"fixture row");
    Check(!FollowVelocity(InvalidRows,Side,Ribbon,Out) && Out==Saved,"bad velocity");
    Check(!InvalidRows.Reserve(MaxRows+1) && InvalidRows.Size()==1,"unbounded data");
}

void GraphCases(const FSparkGraph& G)
{
    FInstance State;
    {
        FRun Empty(G.Plan,State);
        Check(Empty.Execute() && !Empty.Stats().Executed && !Empty.Stats().Bound &&
              Empty.Commit(),"empty demand dispatched work");
    }
    FInputs In;
    In.Window=std::make_shared<const FWindow>(Full(90));
    const auto Ref=Direct(In);
    FOutput Initial;
    Check(Dispatch(G,State,In,Initial),"first run");
    Compare(Ref,Initial);
    Check(Initial.Stats.Executed==5 && Initial.Rows->Keys().size()==FullCount,
          "expected one evaluation and four projections");
    for (std::size_t I=0; I<2; ++I)
    {
        Check(Initial.Discs[I]->size()==FullCount && Initial.Ribbons[I]->size()==FullCount,"draw count");
        for (std::size_t N=0; N<FullCount; ++N)
        {
            const auto& A=Initial.Discs[I]->at(N);
            const auto& B=Initial.Ribbons[I]->at(N);
            const auto& P=Initial.Rows->Column<Centers>()[N];
            const auto& V=Initial.Rows->Column<Velocities>()[N];
            Check(A.Key==B.Key && A.Key==Initial.Rows->Keys()[N] && A.Light==B.Light &&
                  A.Light==Initial.Rows->Column<Lights>()[N],"projection correspondence");
            for (const FQuad* Q:{&A,&B})
                for (const auto Corner:Q->Corners)
                    Check(I==0 ? Near(Corner.Z,P.Z) : Near(Corner.X,P.X),"projection plane");
            const auto Lo=B.Corners[0], Hi=B.Corners[3];
            const float U=I==0 ? V.X : V.Y;
            const float W=I==0 ? V.Y : V.Z;
            const float DeltaU=I==0 ? Hi.X-Lo.X : Hi.Y-Lo.Y;
            const float DeltaW=I==0 ? Hi.Y-Lo.Y : Hi.Z-Lo.Z;
            if (U*U+W*W>1.e-12f)
                Check(Near(U*DeltaW,W*DeltaU) && U*DeltaU+W*DeltaW>0.f,"velocity alignment");
        }
    }
    FOutput Reused;
    Check(Dispatch(G,State,In,Reused) && Reused.Stats.Executed==0 &&
          Reused.Stats.Reused==5 && Initial.Rows==Reused.Rows,"replay reuse");
    Compare(Initial,Reused);

    In.Cameras[1]={{0,1,0},{-1,0,0}};
    ++In.Poses[1];
    FOutput Moved;
    Check(Dispatch(G,State,In,Moved) && Moved.Stats.Executed==2 &&
          Moved.Rows==Initial.Rows && Moved.Discs[0]==Initial.Discs[0] &&
          !Same(Moved.Discs[1],Initial.Discs[1]),"view invalidation");
    Compare(Direct(In),Moved);

    In.RibbonDimensions.Height=.33f;
    ++In.RibbonRevision;
    FOutput Resized;
    Check(Dispatch(G,State,In,Resized) && Resized.Stats.Executed==2 &&
          Resized.Rows==Initial.Rows && Resized.Discs==Moved.Discs,"size invalidation");
    Compare(Direct(In),Resized);

    auto Changed=*In.Window;
    Changed.Sources[0].Radiance+=1.f;
    ++In.Events;
    In.Window=std::make_shared<const FWindow>(Changed);
    FOutput Cancelled;
    Check(Dispatch(G,State,In,Cancelled,false) && Cancelled.Stats.Executed==5,"cancel candidate");
    Check(Cancelled.Rows->Column<Centers>()==Initial.Rows->Column<Centers>() &&
          Cancelled.Rows->Column<Velocities>()==Initial.Rows->Column<Velocities>() &&
          Cancelled.Rows->Column<Lights>()!=Initial.Rows->Column<Lights>(),"intensity isolation");
    auto Broken=In;
    Broken.Cameras[1].Up=Broken.Cameras[1].Right;
    ++Broken.Poses[1];
    FOutput Failed;
    Check(!Dispatch(G,State,Broken,Failed) && !Failed.Rows,"partial projection publication");
    FOutput Retry;
    Check(Dispatch(G,State,In,Retry) && Retry.Stats.Executed==5,"cancel or failure published");
    Compare(Cancelled,Retry);
    Compare(Direct(In),Retry);

    In.ShowRibbons=false;
    FInstance OnlyDiscs;
    FOutput Reduced;
    Check(Dispatch(G,OnlyDiscs,In,Reduced) && Reduced.Stats.Executed==3 &&
          Same(Reduced.Rows,Retry.Rows) && Same(Reduced.Discs[0],Retry.Discs[0]) &&
          Same(Reduced.Discs[1],Retry.Discs[1]) && !Reduced.Ribbons[0],"remove ribbon");
    In.ShowRibbons=true;
    In.ShowDiscs=false;
    FInstance OnlyRibbons;
    Check(Dispatch(G,OnlyRibbons,In,Reduced) && Reduced.Stats.Executed==3 &&
          Same(Reduced.Rows,Retry.Rows) && Same(Reduced.Ribbons[0],Retry.Ribbons[0]) &&
          Same(Reduced.Ribbons[1],Retry.Ribbons[1]) && !Reduced.Discs[0],"remove disc");
    In.ShowRibbons=false;
    FInstance NoViews;
    Check(Dispatch(G,NoViews,In,Reduced) && Reduced.Stats.Executed==1 &&
          Same(Reduced.Rows,Retry.Rows),"world without camera");

    auto Trimmed=Changed;
    Trimmed.Sources.pop_back();
    ++In.Events;
    In.Window=std::make_shared<const FWindow>(Trimmed);
    Check(Dispatch(G,NoViews,In,Reduced) && Reduced.Rows->Keys().size()==FullCount-8,"source removal");
    In.Window=std::make_shared<const FWindow>(Changed);
    ++In.Events;
    Check(Dispatch(G,NoViews,In,Reduced) && Same(Reduced.Rows,Retry.Rows),"same step late source");
    auto Rules=*In.Recipe;
    Rules.Acceleration.X+=2.f;
    In.Recipe=std::make_shared<const FRecipe>(Rules);
    ++In.Rules;
    Check(Dispatch(G,NoViews,In,Reduced) && Reduced.Stats.Executed==1 &&
          Reduced.Rows->Column<Centers>()!=Retry.Rows->Column<Centers>() && Reduced.Rows->Keys()==Retry.Rows->Keys(),
          "recipe invalidation");
    Compare(Direct(In),Reduced);

    FRun Tight(G.Plan,NoViews,{64,1});
    Check(Tight.BindShared(G.Recipe,In.Rules,In.Recipe) &&
          Tight.BindShared(G.Window,In.Events+1,In.Window) && Tight.Require(G.Rows) &&
          !Tight.Execute() && !Tight.Stats().Executed,"temporary memory limit");
    NoViews.Reset();
    Check(Dispatch(G,NoViews,In,Reduced) && Reduced.Stats.Executed==1,"instance generation");
    In.Window=std::make_shared<const FWindow>();
    ++In.Events;
    In.ShowDiscs=In.ShowRibbons=true;
    Check(Dispatch(G,NoViews,In,Reduced) && Reduced.Rows->Keys().empty() &&
          Reduced.Discs[0]->empty() && Reduced.Ribbons[1]->empty(),"empty source window");
}

struct FSummary
{
    std::vector<double> Samples;
    void Print(const char* Name)
    {
        std::sort(Samples.begin(),Samples.end());
        const auto Count=Samples.size();
        std::printf("%s n=%zu median_us=%.3f p95_us=%.3f\n",Name,Count,
                    Samples[Count/2],Samples[(Count*95+99)/100-1]);
    }
};

template<class T>
double Timed(T&& Work)
{
    const auto Begin=FClock::now();
    Work();
    return FUs(FClock::now()-Begin).count();
}

void Benchmark(const FSparkGraph& G)
{
    constexpr int Warmup=12, Count=121;
    FSummary DirectTiming,GraphTiming,ReuseTiming,EmptyTiming;
    FInstance State,EmptyState;
    FInputs In;
    FOutput Reference;
    std::uint64_t Checked=0;
    for (int Frame=0; Frame<Warmup+Count; ++Frame)
    {
        In.Events=static_cast<FRevision>(Frame)+100;
        In.Window=std::make_shared<const FWindow>(Full(In.Events));
        FOutput Candidate,Cached;
        double Baseline=0,GraphTime=0;
        const auto RunDirect=[&]{ Baseline=Timed([&]{Reference=Direct(In);}); };
        const auto RunGraph=[&]{
            GraphTime=Timed([&]{Check(Dispatch(G,State,In,Candidate),"measured graph");});
        };
        if (Frame%2==0) { RunDirect(); RunGraph(); }
        else { RunGraph(); RunDirect(); }
        const double Reuse=Timed([&]{Check(Dispatch(G,State,In,Cached),"measured reuse");});
        const double Empty=Timed([&]{
            FRun Run(G.Plan,EmptyState);
            Check(Run.Execute() && Run.Commit() && Run.Stats().Executed==0,"measured empty");
        });
        Check(Candidate.Stats.Executed==5 && Cached.Stats.Executed==0 && Cached.Stats.Reused==5,
              "unexpected measured dispatch count");
        Compare(Reference,Candidate);
        Compare(Reference,Cached);
        if (Frame<Warmup) continue;
        Checked+=Candidate.Rows->Keys().size();
        DirectTiming.Samples.push_back(Baseline);
        GraphTiming.Samples.push_back(GraphTime);
        ReuseTiming.Samples.push_back(Reuse);
        EmptyTiming.Samples.push_back(Empty);
    }
    Check(Checked==FullCount*Count,"incomplete benchmark");
    const auto RowsBytes=FullCount*(sizeof(FIdentity)+2*sizeof(FVector)+sizeof(FLight));
    std::printf("sources=%zu records=%zu views=%zu quads_per_view=%zu checked_records=%llu "
                "world_bytes=%zu projection_bytes=%zu history_payload_bytes=%zu\n",
                In.Window->Sources.size(),FullCount,Views.size(),FullCount*2,
                static_cast<unsigned long long>(Checked),RowsBytes,4*FullCount*sizeof(FQuad),
                In.Window->Sources.size()*sizeof(FSource));
    DirectTiming.Print("direct");
    GraphTiming.Print("graph");
    ReuseTiming.Print("unchanged");
    EmptyTiming.Print("no_demand");
}
}

int main()
{
    try
    {
        AnalyticCases();
        RejectionCases();
        FSparkGraph G;
        std::string Error;
        const auto Start=FClock::now();
        if (!G.Plan.Compile(Error)) throw std::runtime_error(Error);
        const double CompileTime=FUs(FClock::now()-Start).count();
        GraphCases(G);
        std::printf("compile_us=%.3f\n",CompileTime);
        Benchmark(G);
        std::puts("ComputeSparkCases PASS");
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr,"ComputeSparkCases FAIL %s\n",Error.what());
        return 1;
    }
}
