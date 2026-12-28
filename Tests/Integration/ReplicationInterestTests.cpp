// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplaySchema/GameplayFields.h>
#include <ReplicationFeature/ReplicationFeature.h>
#include <ReplicationSpatial/SpatialCandidates.h>
#include <SceneFeature/SceneSpatialBridge.h>

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using Game = TGameplayFramework<ESpaceDimType::Space3D>;
using R = EReplicationResult;
using Clock = std::chrono::steady_clock;
using Role = EReplicationRole;
constexpr std::uint64_t UnitCount = 10000, Observers = 32;

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr,"Interest %d: %s\n", \
    __LINE__, #__VA_ARGS__); return false; } } while(false)

constexpr std::size_t Budget = 512*1024;
constexpr FReplicationLimits Limits{.MaxPacketBytes=Budget,.MaxInFlight=2};
struct FUnit { std::int32_t Number; FAabb3 Bounds; };
struct FAuthority
{
    FReplicationModel Model{Role::Publisher};
    Game World;
    FReplicationFeature* Host = World.AddFeature<FReplicationFeature>(3,Model);
    std::uint64_t Revision = 1;
    std::uint64_t Hidden = 0;
    bool Fail = false, Dense = false;
    double Micros = 0;

    FAabb3 Area(std::uint64_t Group) const
    {
        if (Dense) return {{0,0,-1},{99,99,1}};
        const float X = Group == 1 ? 10.f : 70.f;
        return {{X,0,-1},{X+7,7,1}};
    }

    bool Initialize(const FGameplaySchema& Type, FEntity& Removed)
    {
        CHECK(Host && Model.Schema().AddDomain({1,"Public",&Type,{{"Number"}}}) && Model.Schema().Seal());
        CHECK(Model.SetRelevance([this](const IECSRegistry& Registry,FEntity E,FReplicationScope S)
        {
            auto* Unit = Registry.GetComponentConst<FUnit>(E);
            return Unit && S.Observer!=Hidden && Area(S.Observer%2+1).Intersects(Unit->Bounds) &&
                (Unit->Number+S.Observer)%4!=0;
        }));
        CHECK(World.Initialize());
        for (std::uint64_t I=1;I<=Observers;++I) CHECK(Host->Open({Scope(I),Role::Publisher,Limits}));
        auto& Registry = World.GetRegistry();
        Removed = Registry.CreateEntity(FReplicationComponent{},FUnit{});
        CHECK(Removed.IsValid() && Registry.DestroyEntity(Removed));
        for (std::uint64_t I=0;I<UnitCount;++I)
        {
            const auto Bounds = FAabb3::FromCenterExtent({float(I%100),float(I/100),0},{.1f,.1f,.1f});
            CHECK(Registry.CreateEntity(FReplicationComponent{I+1,1,0,1},FUnit{int(I),Bounds}).IsValid());
        }
        return true;
    }
    FReplicationScope Scope(std::uint64_t Observer) const {return {3,1,Observer,Model.Schema().Version()};}
    bool Run(std::uint64_t Observer,std::size_t Expected)
    {
        auto S = Scope(Observer);
        auto Begin = Clock::now();
        CHECK(Host->Publish(World,S,Budget)==R::Success);
        Micros += std::chrono::duration<double,std::micro>(Clock::now()-Begin).count();
        CHECK(Model.Stats().Visited==Expected && Model.Stats().Projected==(Observer==Hidden ? 0 : Dense ? 7500u : 48u));
        return true;
    }
};

struct FReceivers
{
    TServiceLease<IReplicationService> Service = GetService<IReplicationService>();
    IReplicationStream* Streams[Observers]{};
    ~FReceivers() { for (auto* P : Streams) if (P) Service->DestroyStream(P); }
};

bool Compare(ISpatialIndex& Index)
{
    auto Type = FGameplaySchema::Native<FUnit>("Unit",{GameplayFields::Input<FUnit>("Number",&FUnit::Number)},true);
    FEntity Old;
    FSpatialCandidates Query;
    FAuthority Scan, Spatial;
    FReceivers Receivers;
    CHECK(Type && Receivers.Service);
    CHECK(Spatial.Model.SetCandidates([&](FReplicationScope S){return FReplicationGroup{1+S.Observer%2,Spatial.Revision};},
        [&](const IECSRegistry&,FReplicationGroup Group,std::vector<FEntity>& List)
        {
            List.push_back(Old);
            List.push_back({});
            const auto Bounds = Spatial.Area(Group.Group);
            return !Spatial.Fail && Query.Append(Index,Bounds,List,1) && (Spatial.Dense || Query.Append(Index,Bounds,List,1));
        }));
    CHECK(Scan.Initialize(*Type,Old) && Spatial.Initialize(*Type,Old));
    for (std::uint64_t I=1;I<=Observers;++I)
    {
        Receivers.Streams[I-1] = Receivers.Service->CreateStream(Spatial.Scope(I),Limits);
        CHECK(Receivers.Streams[I-1]);
    }
    TSpatialSyncBridge<FUnit> Bridge;
    Bridge.Bind(Spatial.World.GetRegistry(),Index);
    struct FRelease { TSpatialSyncBridge<FUnit>& Owned; ~FRelease(){Owned.Unbind();} } Release{Bridge};
    const auto Extract = [](const FUnit& Unit){return Unit.Bounds;};
    struct FWork { const char* Name; int Rounds; bool Moving, Dense; };
    const auto Measure = [&](FWork Work) -> bool
    {
        const auto Rounds = Work.Rounds;
        Scan.Dense = Spatial.Dense = Work.Dense;
        const auto Start = Spatial.Model.Stats();
        std::vector<double> Full, Indexed;
        for (int Round=0;Round<=Rounds;++Round)
        {
            Scan.Hidden = Spatial.Hidden = Round%3 ? 0 : 1;
            for (auto* Side : {&Scan,&Spatial})
            {
                Side->Micros = 0;
                if (Work.Moving)
                {
                    // Exchange two 8 x 8 regions. Maintain identical filtered counts.
                    for (unsigned Y=0;Y<8;++Y) for (unsigned X=0;X<8;++X)
                    {
                        auto& W = Side->World.GetRegistry();
                        auto* A = W.GetComponent<FUnit>(Side->Model.Resolve(11+100*Y+X));
                        auto* B = W.GetComponent<FUnit>(Side->Model.Resolve(71+100*Y+X));
                        CHECK(A && B);
                        std::swap(A->Bounds,B->Bounds);
                    }
                }
                CHECK(Side->World.Tick({.DeltaTime=1./60})==EGameplayTickResult::Success);
            }
            const auto Begin = Clock::now();
            CHECK(Bridge.SyncFromRegistry(Extract));
            Spatial.Micros += std::chrono::duration<double,std::micro>(Clock::now()-Begin).count();
            for (std::uint64_t I=1;I<=Observers;++I)
            {
                const auto S = Scan.Scope(I);
                CHECK(Scan.Run(I,UnitCount) && Spatial.Run(I,Work.Dense ? UnitCount : 64));
                auto Bytes = Scan.Host->State(S)->Packet();
                CHECK(std::ranges::equal(Bytes,Spatial.Host->State(S)->Packet()));
                auto* Dest = Receivers.Streams[I-1];
                CHECK(Dest->Stage(Bytes)==R::Success && Dest->Commit()==R::Success);
                for (auto* Side : {&Scan,&Spatial}) CHECK(Side->Host->Confirm(S,Dest->Ack())==R::Success);
            }
            if (Round) { Full.push_back(Scan.Micros); Indexed.push_back(Spatial.Micros); }
            CHECK(Spatial.Model.Stats().Gathers-Start.Gathers==2ull*(Round+1));
            CHECK(Spatial.Model.Stats().SharedSelections-Start.SharedSelections==(Observers-2)*(Round+1));
        }
        std::ranges::sort(Full);
        std::ranges::sort(Indexed);
        std::printf("interest %s 10000 x 32 median us: scan %.1f spatial %.1f\n", Work.Name,
            Full[Rounds/2], Indexed[Rounds/2]);
        return true;
    };
    CHECK(Measure({"static",15,false,false}));
    CHECK(Measure({"dense",7,false,true}));
    CHECK(Measure({"moving",15,true,false}));
    auto& Host = *Spatial.Host;
    const auto S = Spatial.Scope(1);
    const auto Gathers = Spatial.Model.Stats().Gathers;
    Spatial.Hidden = 0;
    CHECK(Spatial.Run(1,64) && Spatial.Model.Stats().Gathers==Gathers);
    ++Spatial.Revision;
    Spatial.Fail = true;
    CHECK(Host.Publish(Spatial.World,S,16384)==R::Invalid);
    Spatial.Fail = false;
    CHECK(Host.Publish(Spatial.World,S,16384,nullptr,true)==R::Success && Spatial.Model.Stats().Gathers==Gathers+1);
    auto* Entity = Spatial.World.GetRegistry().GetComponent<FUnit>(Spatial.Model.Resolve(71));
    CHECK(Entity);
    Entity->Bounds = FAabb3{{1,1,1},{2,2,2}};
    CHECK(Bridge.SyncFromRegistry(Extract) && Host.Publish(Spatial.World,S,16384,nullptr,true)==R::Success);
    CHECK(Spatial.Model.Stats().Visited==63 && Spatial.Model.Stats().Gathers==Gathers+2);
    return true;
}

struct FTest final : FEngineBase
{
    int OnRun() override
    {
        auto Service = GetSpatialAccelService();
        auto* Index = Service ? Service->CreateIndex({ESpaceDimType::Space3D,10000}) : nullptr;
        if (!Index) return 1;
        const auto Ok = Compare(*Index);
        return Service->DestroyIndex(Index) && Ok ? 0 : 1;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FTest)
