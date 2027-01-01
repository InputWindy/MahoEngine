// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplaySchema/GameplayFields.h>
#include <ReplicationFeature/ReplicationFeature.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <memory>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using FGame = TGameplayWorld<ESpaceDimType::Space3D>;
using Role = EReplicationRole;
using Audience = EReplicationAudience;
using R = EReplicationResult;

using Clock = std::chrono::steady_clock;

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr,"Model %d: %s\n", \
    __LINE__,#__VA_ARGS__); return false; } } while(false)

struct FPlayer
{
    int HP = 100, Local = -1;
    float X = 0;
};
struct FExtra { int Score = 0; };

struct FNode
{
    std::unique_ptr<FGameplaySchema> Type, Extra;
    FReplicationModel Model;
    FGame Game;
    std::size_t PacketBytes = 0;
    FReplicationFeature* Feature = Game.AddFeature<FReplicationFeature>(99, Model);
    explicit FNode(std::uint64_t Local = 0, std::size_t Capacity = 65536)
        : Model(Local ? Role::Subscriber : Role::Publisher, Local, Capacity) {}

    bool Define(bool Load = false, std::uint32_t OwnerPriority = 0)
    {
        Type = FGameplaySchema::Native<FPlayer>("Game.Player",{
            GameplayFields::Input<FPlayer>("HP",&FPlayer::HP),
            GameplayFields::Input<FPlayer>("Local",&FPlayer::Local),
            GameplayFields::Input<FPlayer>("X",&FPlayer::X)
        },true);
        Extra = FGameplaySchema::Native<FExtra>("Game.Score",{
            GameplayFields::Input<FExtra>("Score",&FExtra::Score)
        },true);
        CHECK(Type && Extra && Feature);
        auto& S = Model.Schema();
        CHECK(S.AddDomain({1,"Public",Type.get(),{{"HP"}},Audience::Relevant,100,Load ? 0. : 2.}));
        if (!Load)
        {
            CHECK(S.AddDomain({2,"Player",Type.get(),{{"X"}},Audience::Owner,OwnerPriority}));
            CHECK(S.AddDomain({3,"Others",Type.get(),{{"X",FReplicationQuantization{0,10,2}}},
                Audience::NonOwnerRelevant}));
            CHECK(S.AddDomain({4,"Public",Extra.get(),{{"Score"}}}));
        }
        return S.Seal();
    }

    FReplicationScope Scope(std::uint64_t Peer = 21) const { return {99,1,Peer,Model.Schema().Version()}; }
    bool Open(std::uint64_t Peer = 21)
    {
        FReplicationLimits Limits;
        Limits.MaxPacketBytes = 2 * 1024 * 1024;
        return Feature->Open({Scope(Peer),Model.Role(),Limits});
    }
    const FPlayer* Read(std::uint64_t Id) const
    { return Game.GetRegistry().GetComponentConst<FPlayer>(Model.Resolve(Id)); }

    bool Send(FNode& To, std::size_t Budget = 2 * 1024 * 1024)
    {
        auto S = To.Scope(To.Model.LocalObserver());
        CHECK(Feature->Publish(Game,S,Budget)==R::Success);
        PacketBytes = Feature->State(S)->Packet().size();
        CHECK(To.Feature->Apply(To.Game,S,Feature->State(S)->Packet())==R::Success);
        CHECK(Feature->Confirm(S,To.Feature->State(S)->Ack())==R::Success);
        return true;
    }
};

bool Permissions()
{
    FNode A, B(21,1), C(22);
    bool Visible = true;
    int Events = 0;
    CHECK(A.Define() && B.Define() && C.Define());
    CHECK(A.Model.SetRelevance([&](const auto&,FEntity,FReplicationScope Peer)
    { return Peer.Observer != 21 || Visible; }));
    CHECK(B.Model.Observe("Game.Player",{"X"},[&](const FReplicationChange& Change)
    {
        if (!Change.Initial || !Change.New.FindMapValue("X")) return false;
        auto* Old = Change.Old.FindMapValue("X");
        ++Events;
        return !Old || Old->IsNull();
    }));
    CHECK(A.Game.Initialize() && B.Game.Initialize() && C.Game.Initialize());
    auto S = A.Scope();
    auto Wrong = S;
    Wrong.Schema ^= 1;
    CHECK(!A.Feature->Open({Wrong,Role::Publisher}) && !B.Open(22));
    CHECK(A.Open() && A.Open(22) && B.Open() && C.Open(22));
    auto& Rg = A.Game.GetRegistry();
    const auto E = Rg.CreateEntity(FReplicationComponent{15,1,21,1}, FPlayer{40,77,4.25f}, FExtra{49});
    CHECK(E.IsValid() && A.Send(B) && A.Send(C));
    CHECK(B.Read(15) && B.Read(15)->HP==40 && B.Read(15)->X==4.25f && B.Read(15)->Local==-1);
    CHECK(C.Read(15) && C.Read(15)->X>3.3f && C.Read(15)->X<3.4f);
    CHECK(B.Feature->Dispatch(B.Game) && Events==1);
    const auto E2 = B.Model.Resolve(15);
    CHECK(B.Model.IsOwner(E2) && !C.Model.IsOwner(C.Model.Resolve(15)));
    CHECK(B.Model.Write(E2,*B.Type,1,FGameplayValue::MakeInt(8)));
    const auto Ver = B.Game.GetRegistry().GetComponentWriteVersion();
    CHECK(!B.Model.Write(E2,*B.Type,1,FGameplayValue::MakeDouble(2.5)) && !B.Model.Write(E2,*B.Type,0,FGameplayValue::MakeInt(7)));
    CHECK(B.Game.GetRegistry().GetComponentWriteVersion()==Ver);
    Rg.GetComponent<FPlayer>(E)->HP=25;
    CHECK(A.Game.Tick({.DeltaTime=0.25})==EGameplayTickResult::Success && A.Send(B));
    CHECK(B.Read(15)->HP==40 && B.Game.GetRegistry().GetComponentWriteVersion()==Ver);
    CHECK(A.Game.Tick({.DeltaTime=0.25})==EGameplayTickResult::Success && A.Send(B));
    CHECK(B.Read(15)->HP==25 && B.Read(15)->Local==8);
    const void* Score = TypeToken<FExtra>();
    const FChangeFilterDesc Filter{Score,Ver,true};
    FEntityQueryDesc Query{};
    Query.WithAll={&Score,1};
    Query.ChangedFilters={&Filter,1};
    std::vector<FEntityChunkView> Changed;
    B.Game.GetRegistry().QueryChunksConstRaw(Query,Changed);
    CHECK(Changed.empty());
    CHECK(A.Model.Transfer(E,22) && A.Send(B) && A.Send(C));
    CHECK(!B.Model.IsOwner(E2) && B.Read(15)->X<3.4f && C.Read(15)->X==4.25f && B.Read(15)->Local==8);
    CHECK(B.Feature->Dispatch(B.Game) && Events==2);
    CHECK(Rg.RemoveComponent<FExtra>(E) && A.Send(B) && !B.Game.GetRegistry().HasComponent<FExtra>(E2));
    Visible=false;
    CHECK(A.Send(B) && !B.Model.Resolve(15).IsValid() && !B.Game.GetRegistry().IsAlive(E2));
    Visible=true;
    CHECK(A.Send(B) && B.Read(15) && B.Model.Resolve(15)!=E2);
    CHECK(Rg.DestroyEntity(E) && A.Send(B) && !B.Read(15));
    auto Recycled = Rg.CreateEntity(FReplicationComponent{15,1,21,1},FPlayer{});
    CHECK(A.Feature->Publish(A.Game,S,4096)==R::Invalid);
    Rg.GetComponent<FReplicationComponent>(Recycled)->Generation=2;
    CHECK(A.Send(B) && B.Read(15) && B.Model.IsOwner(B.Model.Resolve(15)));
    CHECK(B.Feature->Close(B.Game,S) && A.Feature->Close(A.Game,S));
    CHECK(!B.Read(15) && !B.Model.Stats().PendingChanges);
    return true;
}

// The owner leaves and comes back between two publications to that peer.
// Its object and domain keys are unchanged. The grant is not.
bool Regrant(bool Mixed)
{
    FNode A, B(21, Mixed ? 2 : 1), C(22);
    CHECK(A.Define() && B.Define() && C.Define());
    int Calls = 0;
    const auto Observe = [&](const FReplicationChange& Change)
    {
        ++Calls;
        const auto* Old = Change.Old.FindMapValue("X");
        const auto* New = Change.New.FindMapValue("X");
        if (Mixed && Calls == 1)
        {
            const auto* HP = Change.New.FindMapValue("HP");
            return HP && HP->AsInt() == 40 && !Old && !New && Change.Initial;
        }
        return Old && Old->IsNull() && New && New->AsDouble() == 7.25 && Change.Initial == !Mixed;
    };
    CHECK(Mixed ? B.Model.Observe("Game.Player", {"X", "HP"}, Observe)
                : B.Model.Observe("Game.Player", {"X"}, Observe));
    CHECK(A.Game.Initialize() && B.Game.Initialize() && C.Game.Initialize());
    CHECK(A.Open() && B.Open() && A.Open(22) && C.Open(22));
    auto& Registry = A.Game.GetRegistry();
    const auto Actor = Registry.CreateEntity(FReplicationComponent{15,1,21,1}, FPlayer{40,77,4.25f});
    CHECK(Actor.IsValid() && A.Send(B) && A.Send(C) && B.Model.Stats().PendingChanges == 1);
    const auto Local = B.Model.Resolve(15);
    CHECK(B.Model.Write(Local, *B.Type, 1, FGameplayValue::MakeInt(19)));
    CHECK(A.Model.Transfer(Actor,22) && A.Send(C) && C.Model.IsOwner(C.Model.Resolve(15)));
    Registry.GetComponent<FPlayer>(Actor)->X = 7.25f;
    CHECK(A.Model.Transfer(Actor,21) && A.Send(C) && !C.Model.IsOwner(C.Model.Resolve(15)));
    CHECK(A.Feature->Publish(A.Game,A.Scope(),KReplicationHeaderBytes-1) == R::Budget);
    CHECK(B.Model.Stats().PendingChanges == 1 && B.Read(15)->X == 4.25f);
    CHECK(A.Send(B) && B.Model.Resolve(15) == Local && B.Read(15)->Local == 19);
    const auto Expected = Mixed ? 2 : 1;
    CHECK(B.Feature->Dispatch(B.Game) && B.Feature->Dispatch(B.Game) && Calls == Expected);
    // Unchanged bytes also become an initial owner observation on renewal.
    CHECK(A.Model.Transfer(Actor,22) && A.Model.Transfer(Actor,21) && A.Send(B));
    CHECK(B.Feature->Dispatch(B.Game) && Calls == Expected + 1);
    return true;
}

bool RegrantInFlight()
{
    FNode A, B(21);
    CHECK(A.Define() && B.Define() && A.Game.Initialize() && B.Game.Initialize());
    const auto S = A.Scope();
    CHECK(A.Feature->Open({S,Role::Publisher,{.MaxInFlight=1}}) && B.Open());
    auto& Registry = A.Game.GetRegistry();
    const auto Actor = Registry.CreateEntity(FReplicationComponent{15,1,21,1}, FPlayer{40,77,4.25f});
    CHECK(Actor.IsValid() && A.Send(B));
    const auto* Stream = A.Feature->State(S);
    Registry.GetComponent<FPlayer>(Actor)->X = 6.25f;
    CHECK(A.Feature->Publish(A.Game,S,4096) == R::Success && Stream->Outstanding() == 1);
    const auto Bytes = Stream->Packet();
    const std::vector<std::byte> Old(Bytes.begin(),Bytes.end());
    CHECK(B.Feature->Apply(B.Game,S,Old) == R::Success);
    const auto Ack = B.Feature->State(S)->Ack();
    const std::vector<std::byte> Delayed(Ack.begin(),Ack.end());
    // The last grant's packet occupies the only retry slot. The first
    // slice can afford only a grant, never both a grant and a field.
    CHECK(A.Model.Transfer(Actor,22) && A.Model.Transfer(Actor,21));
    Registry.GetComponent<FPlayer>(Actor)->X = 7.25f;
    constexpr auto OnlyGrant = KReplicationHeaderBytes + KReplicationOperationBytes + 8;
    CHECK(A.Feature->Publish(A.Game,S,OnlyGrant-9) == R::Budget);
    CHECK(A.Feature->Publish(A.Game,S,OnlyGrant) == R::Success);
    CHECK(Stream->Outstanding() == 1 && !Stream->Staged().Complete);
    CHECK(B.Feature->Apply(B.Game,S,Stream->Retry()) == R::Success);
    CHECK(!B.Read(15) && !B.Model.IsOwner(B.Model.Resolve(15)));
    CHECK(A.Feature->Confirm(S,Delayed) == R::Stale && Stream->Outstanding() == 1);
    CHECK(B.Feature->Apply(B.Game,S,Old) == R::Stale);
    CHECK(A.Feature->Confirm(S,B.Feature->State(S)->Ack()) == R::Success);
    CHECK(A.Send(B) && B.Read(15) && B.Read(15)->X == 7.25f && B.Model.IsOwner(B.Model.Resolve(15)));
    return true;
}

// An owner row and its control record can have the same priority. The
// first slice carries the lower domain ID, invisible until a grant arrives.
bool RegrantBeforeControl(bool Confirm)
{
    FNode A, B(21);
    int Calls = 0;
    CHECK(A.Define(false,UINT32_MAX) && B.Define(false,UINT32_MAX));
    CHECK(B.Model.Observe("Game.Player", {"X"}, [&](const FReplicationChange& Change)
    {
        ++Calls;
        const auto* X = Change.New.FindMapValue("X");
        return Change.Initial && X && X->AsDouble() == 7.25;
    }));
    CHECK(A.Game.Initialize() && B.Game.Initialize() && A.Open() && B.Open());
    auto& Registry = A.Game.GetRegistry();
    const auto Actor = Registry.CreateEntity(FReplicationComponent{15,1,21,1}, FPlayer{40,77,4.25f});
    constexpr auto Slice = KReplicationHeaderBytes + KReplicationOperationBytes + 12;
    const auto S = A.Scope();
    const auto* Sender = A.Feature->State(S);
    const auto* Receiver = B.Feature->State(S);
    CHECK(Actor.IsValid() && A.Feature->Publish(A.Game,S,Slice) == R::Success);
    CHECK(Sender->Staged().Records.size() == 1 && Sender->Staged().Records[0].Key.Domain == 2);
    CHECK(B.Feature->Apply(B.Game,S,Sender->Packet()) == R::Success && !B.Read(15));
    if (Confirm) CHECK(A.Feature->Confirm(S,Receiver->Ack()) == R::Success);
    CHECK(A.Model.Transfer(Actor,22) && A.Model.Transfer(Actor,21));
    Registry.GetComponent<FPlayer>(Actor)->X = 7.25f;
    CHECK(A.Send(B,Slice));
    CHECK(!B.Read(15) && !B.Model.Stats().PendingChanges);
    CHECK(Sender->Current().Full && !Sender->Current().Complete);
    CHECK(A.Send(B) && B.Read(15) && B.Read(15)->X == 7.25f);
    CHECK(B.Feature->Dispatch(B.Game) && Calls == 1);
    return true;
}

bool Load()
{
    constexpr unsigned Count = 10000, Rounds = 36;
    FNode A,B(21);
    CHECK(A.Define(true) && B.Define(true) && A.Game.Initialize() && B.Game.Initialize() && A.Open() && B.Open());
    std::vector<FEntity> Entities;
    auto& Source = A.Game.GetRegistry();
    for (unsigned I=0; I<Count; ++I)
    {
        auto E = Source.CreateEntity(FReplicationComponent{},FPlayer{static_cast<int>(I),0,0});
        CHECK(E.IsValid());
        Entities.push_back(E);
    }
    const auto Start = Clock::now();
    CHECK(A.Send(B));
    const auto Total = std::chrono::duration<double,std::milli>(Clock::now()-Start).count();
    auto Stats = B.Model.Stats();
    CHECK(Stats.Created==Count && A.Model.Stats().Encoded==Count);
    const auto First = Source.GetComponentConst<FReplicationComponent>(Entities[0])->Object;
    CHECK(First && B.Read(First) && B.Read(First)->HP==0);
    std::printf("model first %u objects %.3f ms, %zu bytes\n",Count,Total,A.PacketBytes);
    for (const auto Writes : {0u,1u,Count})
    {
        std::array<double,Rounds> Times{};
        const auto Updated = B.Model.Stats().Updated;
        std::size_t Bytes = 0;
        for (auto& Time : Times)
        {
            CHECK(A.Game.Tick({.DeltaTime=1./60})==EGameplayTickResult::Success);
            for (unsigned I=0; I<Writes; ++I) ++Source.GetComponent<FPlayer>(Entities[I])->HP;
            const auto T = Clock::now();
            CHECK(A.Send(B));
            Time = std::chrono::duration<double,std::milli>(Clock::now()-T).count();
            CHECK(A.Model.Stats().Projected==Count && A.Model.Stats().Encoded+A.Model.Stats().Reused==Count);
            if (!Writes) { CHECK(!A.Model.Stats().Encoded); }
            if (Writes==1) { CHECK(A.Model.Stats().Encoded<Count); }
            CHECK(B.Read(First)->HP==Source.GetComponentConst<FPlayer>(Entities[0])->HP);
            Bytes = A.PacketBytes;
            if (!Writes) { CHECK(Bytes==KReplicationHeaderBytes); }
        }
        CHECK(B.Model.Stats().Updated-Updated==Rounds*Writes);
        std::ranges::sort(Times);
        std::printf("model %u/%u changes, %zu encoded, %zu bytes, p50 %.3f ms, p95 %.3f ms\n",
            Writes,Count,A.Model.Stats().Encoded,Bytes,Times[Rounds/2],Times[Rounds*95/100]);
    }
    CHECK(B.Feature->Close(B.Game,A.Scope()) && !B.Game.GetRegistry().GetEntityCount());
    return true;
}

class FTest final : public FEngineBase
{
    int OnRun() override
    {
        return Permissions() && Regrant(false) && Regrant(true) && RegrantInFlight() &&
            RegrantBeforeControl(true) && RegrantBeforeControl(false) && Load() ? 0 : 1;
    }
};
} // namespace
MAHO_IMPLEMENT_ENGINE(FTest)
