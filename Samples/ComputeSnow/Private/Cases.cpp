#include <ComputeSnow/SnowGraph.h>
#include "Reference.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace
{
using namespace Maho::Compute;
using namespace Maho::ComputeSnow;
namespace R = Maho::ComputeSnow::Reference;

void Check(bool Passed, const char* Condition, int Line)
{
    if (!Passed) throw std::runtime_error("Snow case line "+std::to_string(Line)+" failed: "+Condition);
}

#define REQUIRE(Expr) Check(bool(Expr), #Expr, __LINE__)

void Near(double Got, double Expected)
{
    if (!(std::abs(Got-Expected) <= R::Tolerance))
        throw std::runtime_error("Unexpected snow value "+std::to_string(Got)+", expected "+std::to_string(Expected));
}

FField Initial()
{
    return MakeField(R::Width,R::Height,R::Pitch,{.125f,0});
}

void CompareField(const FField& Next)
{
    REQUIRE(Next.Step == 1 && Next.LastFoot == 2 && Next.LastFlake == 6);
    REQUIRE(Next.Width == R::Width && Next.Height == R::Height && Next.Cells.size() == R::Width*R::Height);
    for (unsigned Y = 0; Y < R::Height; ++Y)
    for (unsigned X = 0; X < R::Width; ++X)
    {
        const auto Cell = Next.Cells[Y*R::Width+X];
        Near(Cell.Depth,R::Depth(X,Y));
        Near(Cell.Compaction,R::Compression(X,Y));
        Near(Cell.Depth*(1.+Cell.Compaction),.25);
    }
}

void DirectCases()
{
    FField Before = Initial(), Next;
    FHits Hits;
    REQUIRE(HitTest(Before,R::Particles(),Hits));
    REQUIRE(Hits.Contacts.size()==2 && Hits.Contacts[0].Id==1 && Hits.Contacts[1].Id==5);
    REQUIRE(Advance(Before,R::Tracks(),Hits,Next));
    CompareField(Next);
    REQUIRE(Before==Initial());
    const auto Saved = Next;
    REQUIRE(!Advance(Before,R::Tracks(),Hits,Before));
    auto Bad = R::Tracks();
    Bad.Feet.back().Id = Bad.Feet.front().Id;
    REQUIRE(!Advance(Before,Bad,Hits,Next));
    Bad = R::Tracks();
    Bad.Feet.front().RadiusX = 0;
    REQUIRE(!Advance(Before,Bad,Hits,Next));
    Bad = R::Tracks();
    Bad.Snowfall = std::numeric_limits<float>::quiet_NaN();
    REQUIRE(!Advance(Before,Bad,Hits,Next));
    Bad.Feet.resize(MaxBatch+1);
    Bad.Snowfall = 0.f;
    REQUIRE(!Advance(Before,Bad,Hits,Next));
    REQUIRE(Next==Saved);
    REQUIRE(!HitTest(Next,R::Particles(),Hits)); // Already consumed this step.
    auto Stale = R::Particles();
    Stale.Step = 2;
    REQUIRE(!HitTest(Next,Stale,Hits)); // Old event IDs, new step number.
    REQUIRE(Hits.Step==1 && Hits.LastFlake==6);

    const auto Bare = MakeField(1,1,.1f,{});
    REQUIRE(Advance(Bare,{1,0,{{1,0,0,1,1,1}}},{1,0,{}},Next));
    REQUIRE(Next.Cells.front()==FCell{});
    FSurface Surface;
    REQUIRE(Displace(Next,Surface) && Surface.size()==1 && Surface[0].NZ==1.f);
    FProjection Projected;
    REQUIRE(!Project(Surface,{0,0},Projected));
    FCell Output{1.f,1.f};
    REQUIRE(!Probe(Next,{1,0},Output) && Output.Depth==1.f);
    REQUIRE(MakeField(MaxCells+1,1,1,{}).Cells.empty());
    REQUIRE(MakeField(0,1,1,{}).Cells.empty());
    REQUIRE(MakeField(1,1,0,{}).Cells.empty());
    REQUIRE(MakeField(1,1,1,{0,1}).Cells.empty());
    auto Packed = MakeField(1,1,1,{.125f,1});
    REQUIRE(Advance(Packed,{1,.125f,{}},{1,0,{}},Next));
    Near(Next.Cells.front().Depth,.25);
    Near(Next.Cells.front().Compaction,.5);
    // Maximum accepted field and batch. Simultaneous stamps saturate, never invert.
    Packed = MakeField(256,256,.125f,{.25f,0});
    FTracks Full{1,0,{}};
    for (unsigned I=1; I<=MaxBatch; ++I) Full.Feet.push_back({I,0,0,.1f,.1f,.5f});
    REQUIRE(Advance(Packed,Full,{1,0,{}},Next));
    Near(Next.Cells.front().Depth,.125);
    Near(Next.Cells.back().Depth,.25);
}

void BindStep(const FSnowGraph& G, FRun& Run)
{
    REQUIRE(Run.Bind(G.Previous,0,Initial()));
    REQUIRE(Run.Bind(G.Tracks,1,R::Tracks()));
    REQUIRE(Run.Bind(G.Particles,1,R::Particles()));
    REQUIRE(Run.Bind(G.Point,1,FProbe{4,3}));
}

void RequireViews(const FSnowGraph& G, FRun& Run)
{
    REQUIRE(Run.Bind(G.Camera,1,FView{1,0},11));
    REQUIRE(Run.Bind(G.Camera,1,FView{0,1},22));
    REQUIRE(Run.Require(G.Projection,11) && Run.Require(G.Projection,22));
    REQUIRE(Run.Require(G.Projection,11)); // Duplicate requirement must coalesce.
    REQUIRE(Run.Require(G.Surface) && Run.Require(G.Material) && Run.Require(G.Sample));
    REQUIRE(Run.Require(G.Next));
}

void CompareViews(const FSnowGraph& G, const FRun& Run)
{
    auto Surface = Run.Get<FSurface>(G.Surface);
    auto Material = Run.Get<FMaterial>(G.Material);
    auto A = Run.Get<FProjection>(G.Projection,11);
    auto B = Run.Get<FProjection>(G.Projection,22);
    REQUIRE(Surface && Material && A && B && Surface->size()==R::Width*R::Height);
    REQUIRE(Material->size()==Surface->size() && A->size()==Surface->size() && B->size()==Surface->size());
    for (unsigned Y = 0; Y < R::Height; ++Y)
    for (unsigned X = 0; X < R::Width; ++X)
    {
        const auto I = Y*R::Width+X;
        const double H = R::Depth(X,Y), U = X*double(R::Pitch), V = Y*double(R::Pitch);
        const auto& P = (*Surface)[I];
        Near(P.X,U);
        Near(P.Y,V);
        Near(P.Z,H);
        REQUIRE(R::TangentPlane(X,Y,P));
        const auto& M = (*Material)[I];
        Near(M.Coverage,H*4);
        Near(M.Compaction,R::Compression(X,Y));
        Near(M.Roughness,.95-.5*R::Compression(X,Y));
        Near((*A)[I].X,U);
        Near((*B)[I].X,V);
        // Invert the tilt to compare world forward and displacement.
        Near(.6*(*A)[I].Y+.8*(*A)[I].Depth,V);
        Near(.6*(*B)[I].Y+.8*(*B)[I].Depth,-U);
        Near(.8*(*A)[I].Y-.6*(*A)[I].Depth,H);
        Near(.8*(*B)[I].Y-.6*(*B)[I].Depth,H);
    }
}

void GraphCases(const FSnowGraph& G)
{
    FInstance World, Other;
    {
        FRun Empty(G.Plan,World);
        REQUIRE(Empty.Execute() && Empty.Stats().Executed==0 && Empty.Stats().TemporaryBytes==0);
    }
    {
        FRun Limited(G.Plan,World,{.MaxTemporaryBytes=MaxCells*sizeof(float)-1});
        BindStep(G,Limited);
        REQUIRE(Limited.Require(G.Next));
        REQUIRE(!Limited.Execute() && Limited.Stats().Executed==0);
    }
    {
        FRun Bad(G.Plan,World);
        BindStep(G,Bad);
        REQUIRE(Bad.Bind(G.Camera,0,FView{0,0},11) && Bad.Require(G.Projection,11));
        REQUIRE(!Bad.Execute() && !Bad.Error().empty());
    }
    {
        FRun Candidate(G.Plan,World);
        BindStep(G,Candidate);
        RequireViews(G,Candidate);
        REQUIRE(Candidate.Execute() && Candidate.Stats().Executed==7);
        CompareViews(G,Candidate);
        Candidate.Cancel();
        REQUIRE(!Candidate.Commit() && !Candidate.Get<FField>(G.Next));
    }
    FRun Main(G.Plan,World);
    BindStep(G,Main);
    RequireViews(G,Main);
    REQUIRE(Main.Execute() && Main.Stats().Executed==7);
    auto Next = Main.Get<FField>(G.Next);
    REQUIRE(Next);
    CompareField(*Next);
    CompareViews(G,Main);
    REQUIRE(Main.Commit());
    REQUIRE(!Main.Commit()); // No double publication of an accepted candidate.

    FRun Headless(G.Plan,Other);
    BindStep(G,Headless);
    REQUIRE(Headless.Require(G.Next) && Headless.Require(G.Sample));
    REQUIRE(Headless.Execute() && Headless.Stats().Executed==3);
    REQUIRE(!Headless.Get<FSurface>(G.Surface) && !Headless.Get<FMaterial>(G.Material));
    REQUIRE(!Headless.Get<FProjection>(G.Projection,11));
    auto Bare = Headless.Get<FField>(G.Next);
    auto Sample = Headless.Get<FCell>(G.Sample);
    REQUIRE(Bare && *Bare==*Next && Sample && *Sample==Next->Cells[3*R::Width+4]);
    REQUIRE(Headless.Commit());

    FRun ChangedView(G.Plan,World);
    BindStep(G,ChangedView);
    REQUIRE(ChangedView.Bind(G.Camera,2,FView{-1,0},11));
    REQUIRE(ChangedView.Require(G.Projection,11) && ChangedView.Require(G.Next));
    REQUIRE(ChangedView.Execute() && ChangedView.Stats().Executed==1);
    auto Rotated = ChangedView.Get<FProjection>(G.Projection,11);
    auto Shared = ChangedView.Get<FField>(G.Next);
    REQUIRE(Rotated && Shared && *Shared==*Next);
    Near((*Rotated)[4].X,-.5);
    REQUIRE(ChangedView.Commit());

    // Rebind the confirmed snapshot. No previous state or event log is
    // available here. A material-only consumer cannot advance simulation.
    FRun ShadeOnly(G.Plan,Other);
    REQUIRE(ShadeOnly.BindShared(G.Next,Next->Step,Bare));
    REQUIRE(ShadeOnly.Require(G.Material));
    REQUIRE(ShadeOnly.Execute() && ShadeOnly.Stats().Executed==1);
    REQUIRE(!ShadeOnly.Get<FHits>(G.Hits) && !ShadeOnly.Get<FSurface>(G.Surface));
    auto Material = ShadeOnly.Get<FMaterial>(G.Material);
    REQUIRE(Material && Material->size()==Bare->Cells.size());
    Near((*Material)[3*R::Width+4].Roughness,.45);

    // A second accepted step consumes fresh snow only. Dropping the old
    // event cursors or applying the previous footprint again would fail.
    FRun Second(G.Plan,World);
    REQUIRE(Second.BindShared(G.Previous,1,Next));
    REQUIRE(Second.Bind(G.Tracks,2,FTracks{2,.125f,{}}));
    REQUIRE(Second.Bind(G.Particles,2,FParticles{2,{}}));
    REQUIRE(Second.Require(G.Next) && Second.Execute() && Second.Stats().Executed==2);
    auto Updated = Second.Get<FField>(G.Next);
    REQUIRE(Updated && Updated->Step==2 && Updated->LastFoot==2 && Updated->LastFlake==6);
    Near(Updated->Cells[3*R::Width+4].Depth,.25);
    Near(Updated->Cells[3*R::Width+4].Compaction,.5);
    REQUIRE(Second.Commit());
    CompareField(*Next); // Pinned prior result remains immutable.
}

void Measure(const FSnowGraph& G)
{
    using FClock = std::chrono::steady_clock;
    constexpr unsigned Repeats = 256;
    const auto Time = [](FClock::time_point Start)
    {
        return std::chrono::duration<double,std::micro>(FClock::now()-Start).count()/Repeats;
    };
    const auto Input = Initial();
    const auto Tracks = R::Tracks();
    const auto Particles = R::Particles();
    FField Direct;
    auto Start = FClock::now();
    for (unsigned I=0; I<Repeats; ++I)
    {
        FHits Hits;
        REQUIRE(HitTest(Input,Particles,Hits) && Advance(Input,Tracks,Hits,Direct));
    }
    const double Serial = Time(Start);
    FInstance World;
    Start = FClock::now();
    for (unsigned I=0; I<Repeats; ++I)
    {
        FRun Empty(G.Plan,World);
        REQUIRE(Empty.Execute() && !Empty.Stats().Executed);
    }
    const double Idle = Time(Start);
    std::size_t Calls = 0;
    Start = FClock::now();
    for (unsigned I=0; I<Repeats; ++I)
    {
        FRun Loaded(G.Plan,World);
        REQUIRE(Loaded.Bind(G.Previous,0,Input) && Loaded.Bind(G.Tracks,1,Tracks)
            && Loaded.Bind(G.Particles,1,Particles) && Loaded.Require(G.Next));
        REQUIRE(Loaded.Execute());
        auto Result = Loaded.Get<FField>(G.Next);
        REQUIRE(Result && *Result==Direct);
        Calls += Loaded.Stats().Executed;
    }
    const double LoadedTime = Time(Start);
    REQUIRE(Calls==2*Repeats);
    std::printf("snow trial: %u repetitions, direct %.3f us, empty %.3f us, uncached two kernels %.3f us\n",
                Repeats,Serial,Idle,LoadedTime);
}
}

int main() try
{
    DirectCases();
    FSnowGraph Graph;
    std::string Error;
    if (!Graph.Plan.Compile(Error)) throw std::runtime_error(Error);
    GraphCases(Graph);
    Measure(Graph);
    std::puts("snow passed: 63 reference samples, impacts, material, geometry, two views, headless and retry");
    return 0;
}
catch (const std::exception& Error)
{
    std::fprintf(stderr,"%s\n",Error.what());
    return 1;
}
