// Copyright (c) 2026 Maho Engine contributors.
// Opt-in CPU workload. Call Run() from the benchmark branch of the engine
// entry point, after module startup and before creating any graphics device.
#pragma once
#include <GPUDriven/Detail/HierarchyData.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Maho::GPUDriven::RefitWorkloads
{
using namespace Gameplay;
using FPacket = std::shared_ptr<const FScene>;
using FTree = std::shared_ptr<const FHierarchy>;
using FClock = std::chrono::steady_clock;

inline void Require(bool Ok, const char* Message)
{
    if (!Ok) throw std::runtime_error(Message);
}

// One real instanced draw with one section per instance. The same identities
// are published through UpdateTransforms, so sparse pairs share sealed pages.
struct FPopulation
{
    static constexpr FAssetGuid Mesh{14,1}, Material{14,2}, Stream{14,3};
    std::vector<FMeshInstance> Items;
    std::uint64_t Revision = 0;

    FPopulation(unsigned Count, bool Urban) : Items(Count)
    {
        std::uint32_t State = 0x12345678u;
        auto Sample = [&] { State = State*1664525u+1013904223u; return float(State>>24u)/256.f; };
        for (unsigned I=0; I<Count; ++I)
        {
            auto& V=Items[I];
            V.Identity={I+1,1};
            const auto X=float(I%256u)-128.f, Y=float(I/256u)-64.f;
            const float H=Urban ? 4.f+Sample()*48.f : 1.f+Sample()*4.f;
            const float W=Urban ? 3.f+Sample()*2.f : .3f+Sample();
            auto& T=V.LocalTransform;
            T.Scale={W,Urban ? 3.f : W,H};
            T.Position.X=Urban ? 12.f*X : 3.f*X+Sample()*2.f;
            T.Position.Y=Urban ? 12.f*Y : 3.f*Y+Sample()*2.f;
            T.Position.Z=H;
        }
    }

    FRenderSceneSnapshot Publish(const FRenderSceneSnapshot& Before={})
    {
        auto Next=std::make_shared<FRenderScenePacket>();
        Next->Revision=++Revision;
        auto Page=std::make_shared<FRenderProxyPage>();
        auto& P=Page->Proxies.emplace_back();
        P.Object=1;
        P.RelativeWorldAabb={{-4096,-4096,-256},{4096,4096,256}};
        P.Payload=FInstancedStaticMeshProxy{Mesh,{}, {Stream,0,static_cast<unsigned>(Items.size()),Revision},
                                           FRenderLod{0,0,0}};
        Next->Pages.push_back(Page);
        if (Before) FRenderScenePacket::SetChanges(Before,Next,{{P.Key(),0,0}});
        return Next;
    }

    FPacket Import(const IBackend& Backend)
    {
        FMeshAssetMeta Meta{};
        for (int Axis=0; Axis<3; ++Axis) { Meta.BoundsMin[Axis]=-1; Meta.BoundsMax[Axis]=1; }
        Meta.BoundingRadius=2;
        Meta.MaterialSlots={{"Surface",Material}};
        Meta.Lods={{0,3,3,0,1.f,{{0,3,0}}}};
        FStaticMeshLodPayload Lod;
        Lod.Vertices.resize(3);
        for (unsigned I=0; I<3; ++I)
        {
            auto& P=Lod.Vertices[I].Position;
            P[0]=I==1 ? 1.f : -1.f;
            P[1]=I==2 ? 1.f : -1.f;
            P[2]=I==0 ? -1.f : 1.f;
        }
        Lod.Indices={0,1,2};
        const FMeshSource Geometry{Mesh,0,&Meta,{&Lod,1},{}};
        const auto Snapshot=Publish();
        const FMeshInstanceStreamView Instances{Stream,Revision,Items};
        std::string Error;
        auto Scene=Backend.Build({Snapshot,{&Geometry,1},{&Instances,1},{},{},{&Material,1}},Error);
        if (!Scene) throw std::runtime_error("refit import: "+Error);
        Require(Scene->Candidates.size()==Items.size(),"unexpected instance/section count");
        return Scene;
    }

    FPacket Move(const IBackend& Backend,const FPacket& Last,unsigned Count,unsigned Frame)
    {
        const auto Next=Publish(Last->Snapshot);
        std::vector<FMeshInstanceTransformChange> Changes;
        Changes.reserve(Count);
        for (unsigned I=0; I<Count; ++I)
        {
            // A coprime stride spreads movers across the page directory.
            auto& V=Items[(I*719u+127u)%Items.size()];
            auto& T=V.LocalTransform;
            T.Position.X+=(Frame%32u<16u ? .125 : -.125);
            if (Count==16) T.Scale.Z+=(Frame%32u<16u ? .0625f : -.0625f);
            Changes.push_back({(*Next)[0].Key(),V.Identity,T});
        }
        std::string Error;
        auto Scene=Backend.UpdateTransforms(*Last,Next,Changes,Error);
        if (!Scene) throw std::runtime_error("refit update: "+Error);
        return Scene;
    }
};

// Independently check every leaf against the packet and every interior node
// against the union of its two children. DFS shapes can differ after repartition.
inline void Audit(const FTree& Tree,const FPacket& Scene)
{
    Require(Tree && Tree->Scene==Scene && Tree->Topology && Tree->Storage,"bad scene ownership");
    const auto Nodes=Tree->Nodes;
    const auto& Leaves=Tree->Topology->Leaves;
    const auto Count=Scene->Candidates.size();
    Require(Count && Leaves.size()==Count && Nodes.size()==2*Count-1 && Nodes[0].End==Nodes.size(),
            "invalid hierarchy size");
    std::size_t Seen=0;
    for (std::size_t I=0; I<Nodes.size(); ++I)
    {
        const auto& N=Nodes[I];
        Require(N.End>I && N.End<=Nodes.size(),"bad DFS escape");
        if (N.Candidate!=UINT32_MAX)
        {
            Require(N.Candidate<Count && Leaves[N.Candidate]==I && N.End==I+1,"bad leaf");
            const auto& C=Scene->Candidates[N.Candidate];
            for (unsigned K=0; K<3; ++K)
                Require(N.Min[K]==C.Center[K]-C.HalfSize[K] && N.Max[K]==C.Center[K]+C.HalfSize[K],
                        "incorrect leaf box");
            ++Seen;
        }
        else
        {
            Require(I+1<N.End,"missing children");
            const auto& A=Nodes[I+1];
            Require(A.End>I+1 && A.End<N.End && Nodes[A.End].End==N.End,"broken DFS children");
            const auto& B=Nodes[A.End];
            for (unsigned K=0; K<3; ++K)
                Require(N.Min[K]==std::min(A.Min[K],B.Min[K]) && N.Max[K]==std::max(A.Max[K],B.Max[K]),
                        "incorrect interior box");
        }
    }
    Require(Seen==Count,"missing leaves");
    unsigned Cursor=0;
    for (const auto Root:Tree->Roots)
    {
        Require(Root>=Cursor && Root<Nodes.size() && Nodes[Root].End-Root<=63,"invalid GPU root");
        while (Cursor<Root) Require(Nodes[Cursor++].Candidate==UINT32_MAX,"skipped leaf");
        Cursor=Nodes[Root].End;
    }
    Require(Cursor==Nodes.size(),"incomplete GPU frontier");
}

inline void FullComparison(const FTree& Tree,ISpatialAccelService& Spatial)
{
    const auto Full=BuildHierarchy(Tree->Scene,Spatial);
    Audit(Full,Tree->Scene);
    Require(Tree->Nodes[0].Min==Full->Nodes[0].Min && Tree->Nodes[0].Max==Full->Nodes[0].Max,
            "root differs from full build");
    for (std::size_t I=0; I<Full->Topology->Leaves.size(); ++I)
    {
        const auto& A=Tree->Nodes[Tree->Topology->Leaves[I]];
        const auto& B=Full->Nodes[Full->Topology->Leaves[I]];
        Require(A.Min==B.Min && A.Max==B.Max,"leaf differs from full build");
    }
}

// A deep copy catches in-place edits even if all old handles still alias the
// same storage. A different generation of the SDK may add topology metadata.
struct FFrozen
{
    FTree Tree;
    FHierarchy::FNodes Nodes;
    std::vector<std::uint32_t> Roots,Leaves;
    explicit FFrozen(const FTree& T) : Tree(T),Nodes(*T->Storage),Roots(T->Topology->Roots),Leaves(T->Topology->Leaves) {}
    void Check() const
    {
        Require(Tree->Nodes.size()==Nodes.size() && !std::memcmp(Nodes.data(),Tree->Nodes.data(),Tree->Nodes.size_bytes())
                && Roots==Tree->Topology->Roots && Leaves==Tree->Topology->Leaves,"prior snapshot mutated");
        Audit(Tree,Tree->Scene);
    }
};

struct FSample
{
    double Us{};
    std::size_t Rows{};
    int Compared=-1, Changed=-1, Visits=-1, Dense=-1;
    template<class T> void Counters(const T& Value)
    {
        if constexpr (requires { Value.Refit.ComparedRows; Value.Refit.ChangedLeaves; Value.Refit.InternalVisits; Value.Refit.Dense; })
        {
            Compared=int(Value.Refit.ComparedRows); Changed=int(Value.Refit.ChangedLeaves);
            Visits=int(Value.Refit.InternalVisits); Dense=int(Value.Refit.Dense);
        }
    }
};

inline void Report(const char* Name,const std::vector<FSample>& Samples,unsigned Warm,unsigned Changes)
{
    std::vector<double> Times;
    for (const auto& S:Samples)
    {
        std::printf("refit_sample workload=%s frame=%zu rows=%zu us=%.3f compared=%d changed=%d internal=%d dense=%d\n",
                    Name,Times.size(),S.Rows,S.Us,S.Compared,S.Changed,S.Visits,S.Dense);
        Times.push_back(S.Us);
    }
    std::sort(Times.begin(),Times.end());
    const double Mean=std::accumulate(Times.begin(),Times.end(),0.)/double(Times.size());
    std::printf("refit_summary workload=%s warm=%u n=%zu edits=%u mean_us=%.3f p95_us=%.3f max_us=%.3f\n",
                Name,Warm,Times.size(),Changes,Mean,Times[(Times.size()*95+99)/100-1],Times.back());
    std::fflush(stdout);
}

inline void Exercise(const char* Name,ISpatialAccelService& Spatial,const IBackend& Backend,
                     unsigned Count,unsigned Edits,bool Urban)
{
    const auto Initial=Spatial.GetIndexCount();
    FPopulation World(Count,Urban);
    const auto Base=World.Import(Backend);
    auto Prior=BuildHierarchy(Base,Spatial);
    Audit(Prior,Base);
    const FFrozen First(Prior);
    const bool Demolish=Edits==0;
    FPacket Broken;
    if (Demolish)
    {
        auto Cut=World;
        std::erase_if(Cut.Items,[](const auto& Item){return Item.Identity.Index%8u==0;});
        Broken=Cut.Import(Backend);
    }
    // Keep import, transform publication, diagnostics, full rebuild comparisons
    // and retirement of the previous tree outside the measured call.
    const unsigned Warm=Demolish ? 4 : 16, N=Demolish ? 32 : 128;
    std::vector<FSample> Samples;
    Samples.reserve(N);
    for (unsigned I=0; I<Warm+N; ++I)
    {
        const auto Next=Demolish ? ((I&1u) ? Base : Broken) : World.Move(Backend,Prior->Scene,Edits,I);
        const auto Begin=FClock::now();
        auto Tree=BuildHierarchy(Next,Spatial,Prior);
        const auto End=FClock::now();
        Require(Tree && Tree->Scene==Next,"failed to publish hierarchy");
        if (I>=Warm)
        {
            auto& S=Samples.emplace_back();
            S.Us=std::chrono::duration<double,std::micro>(End-Begin).count();
            S.Rows=Next->Candidates.size();
            S.Counters(*Tree);
        }
        if (I<2 || I+1==Warm+N)
        {
            Audit(Tree,Next);
            FullComparison(Tree,Spatial);
            Audit(Prior,Prior->Scene);
        }
        Prior=std::move(Tree);
    }
    // Reorder the actual instance stream at fixed count. Preserve Prior for
    // comparison after a dense refit, a rejected update and a valid recovery.
    const FFrozen Last(Prior);
    std::reverse(World.Items.begin(),World.Items.end());
    const auto Reordered=World.Import(Backend);
    const auto Dense=BuildHierarchy(Reordered,Spatial,Prior);
    Audit(Dense,Reordered);
    FullComparison(Dense,Spatial);
    auto Bad=std::make_shared<FScene>(*Reordered);
    Bad->Candidates.front().Center[0]+=12.f;
    Bad->Candidates.back().HalfSize[1]=-1.f;
    Require(!BuildHierarchy(Bad,Spatial,Dense),"invalid bounds accepted");
    Audit(Dense,Reordered);
    const auto Recovered=BuildHierarchy(Prior->Scene,Spatial,Dense);
    Audit(Recovered,Prior->Scene);
    FullComparison(Recovered,Spatial);
    First.Check();
    Last.Check();
    Require(Spatial.GetIndexCount()==Initial,"spatial index leaked");
    Report(Name,Samples,Warm,Demolish ? Count/8u : Edits);
}

inline int Run()
{
    try
    {
        auto Spatial=GetSpatialAccelService();
        auto Backend=CreateBackend();
        Require(Spatial && Backend,"refit workload services unavailable");
        Exercise("forest",*Spatial,*Backend,65536,1,false);
        Exercise("city",*Spatial,*Backend,32768,16,true);
        Exercise("moving100",*Spatial,*Backend,65536,100,false);
        Exercise("demolition_restore",*Spatial,*Backend,4096,0,true);
        std::printf("refit_workloads passed 4 workloads, full builds, DFS, bounds, snapshots, reorder and recovery\n");
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr,"refit_workloads failed: %s\n",Error.what());
        return 1;
    }
}
} // namespace Maho::GPUDriven::RefitWorkloads
