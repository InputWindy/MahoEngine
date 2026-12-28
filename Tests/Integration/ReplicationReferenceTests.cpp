// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplaySchema/GameplayFields.h>
#include <ReplicationFeature/ReplicationFeature.h>
#include <ScriptFeature/GameplayScripts.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using FGame = TGameplayFramework<ESpaceDimType::Space2D>;
using R = EReplicationResult;
using Role = EReplicationRole;
using Audience = EReplicationAudience;
using Ref = EReplicationReference;
using FBytes = std::vector<std::byte>;

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr,"Replication references %d: %s\n", \
    __LINE__,#__VA_ARGS__); return false; } } while(false)

struct FLink
{
    std::int32_t Score = 0, Local = -1;
    FEntity Target{}, Secret{};
};
struct FPart { FEntity Parent{}; };

auto LinkSchema(bool* Reject = nullptr)
{
    auto Target = ReplicatedEntity("Target",&FLink::Target);
    if (Reject)
    {
        Target.Write = [Reject, Set = Target.Write](FLink& Row, const FGameplayValue& Value)
        {
            return (!*Reject || Row.Score!=11 || !Value.AsInt()) && Set(Row, Value);
        };
    }
    return FGameplaySchema::Native<FLink>("Link", {
        GameplayFields::Input<FLink>("Score",&FLink::Score),
        std::move(Target), ReplicatedEntity("Secret",&FLink::Secret)}, true);
}

bool Codec()
{
    auto Type = LinkSchema();
    FReplicationSchema Contract;
    CHECK(Type && !Contract.AddDomain({1,"A",Type.get(),{{"Target"}}}));
    CHECK(!Contract.AddDomain({1,"A",Type.get(),{{"Score",{},Ref::Entity}}}));
    CHECK(!Contract.AddDomain({1,"A",Type.get(),{{"Target",{},Ref::Parent}},Audience::Owner}));
    CHECK(Contract.AddDomain({1,"A",Type.get(),{{"Score"},{"Target",{},Ref::Entity}}}));
    CHECK(Contract.Seal() && Contract.HasReferences() && !Contract.HasParent());
    FLink Source{45,0,{7,13}}, Target{12,1,{8,24}};
    FBytes Bytes{std::byte{1}};
    CHECK(!Contract.Encode(1,&Source,Bytes) && Bytes.size()==1);
    const FReplicationObject Remote{0x0102030405060708ull,0x090a0b0c};
    CHECK(Contract.Encode(1,&Source,Bytes,[&](FEntity E)
    { return E==Source.Target ? Remote : FReplicationObject{}; }));
    CHECK(Bytes.size()==24);
    for (unsigned I=0; I<12; ++I) CHECK(std::to_integer<unsigned>(Bytes[12+I])==I+1);
    FReplicationObject Pair;
    CHECK(Contract.ReadReference(1,Bytes,1,Pair) && Pair==Remote);
    CHECK(!Contract.Decode(1,Bytes,&Target) && Target.Score==12 && Target.Target==FEntity{8,24});
    CHECK(Contract.Decode(1,Bytes,&Target,[&](FReplicationObject Id)
    { return Id==Remote ? FEntity{4,56} : FEntity{}; }));
    CHECK(Target.Score==45 && Target.Target==FEntity{4,56} && Target.Local==1);
    const auto Original = Bytes;
    CHECK(!Contract.Encode(1,&Source,Bytes,[](auto){return FReplicationObject{1ull<<63,2};}));
    CHECK(Bytes==Original);
    Bytes[12] |= std::byte{0x80};
    CHECK(!Contract.ValidatePayload(1,Bytes) && !Contract.ReadReference(1,Bytes,1,Pair) && Pair==Remote);
    CHECK(!Contract.Decode(1,Bytes,&Target,[](auto){return FEntity{};}) && Target.Target==FEntity{4,56});
    Bytes=Original;
    std::fill(Bytes.end()-4,Bytes.end(),std::byte{});
    CHECK(!Contract.Decode(1,Bytes,&Target,[](auto){return FEntity{};}) && Target.Target==FEntity{4,56});
    return true;
}

struct FNode
{
    bool Reject = false;
    std::unique_ptr<FGameplaySchema> Type = LinkSchema(&Reject);
    std::unique_ptr<FGameplaySchema> Part = FGameplaySchema::Native<FPart>("Part",{
        ReplicatedEntity("Parent",&FPart::Parent)},true);
    FReplicationModel Model;
    FGame Game;
    FReplicationFeature* Link = Game.AddFeature<FReplicationFeature>(99,Model);
    explicit FNode(std::uint64_t Observer=0)
        : Model(Observer ? Role::Subscriber : Role::Publisher, Observer) {}

    bool Define(bool Parents = false)
    {
        auto& S = Model.Schema();
        CHECK(Link && Type && Part);
        CHECK(S.AddDomain({1,"State",Type.get(),{{"Score"},{"Target",{},Ref::Entity}}}));
        CHECK(S.AddDomain({2,"Owner",Type.get(),{{"Secret",{},Ref::Entity}},Audience::Owner}));
        if (Parents) CHECK(S.AddDomain({3,"Parent",Part.get(),{{"Parent",{},Ref::Parent}}}));
        return S.Seal();
    }
    FReplicationScope Scope(std::uint64_t Peer=21) const { return {99,1,Peer,Model.Schema().Version()}; }
    bool Start(std::uint64_t Peer=21)
    {
        return Game.Initialize() && Link->Open({Scope(Peer),Model.Role()});
    }
    const FLink* Read(std::uint64_t Object) const
    {
        return Game.GetRegistry().GetComponentConst<FLink>(Model.Resolve(Object));
    }
    const FPart* Child(std::uint64_t Object) const
    {
        return Game.GetRegistry().GetComponentConst<FPart>(Model.Resolve(Object));
    }
    bool Send(FNode& To, std::size_t Budget = 4096)
    {
        const auto S = Scope(To.Model.LocalObserver());
        CHECK(Link->Publish(Game,S,Budget)==R::Success);
        auto Packet = Link->State(S)->Packet();
        CHECK(To.Link->Apply(To.Game,S,Packet)==R::Success);
        CHECK(To.Link->Apply(To.Game,S,Packet)==R::Duplicate);
        return Link->Confirm(S,To.Link->State(S)->Ack())==R::Success;
    }
};

constexpr auto OneRow = KReplicationHeaderBytes + KReplicationOperationBytes + 24;

bool LateTarget()
{
    FNode A,B(21);
    CHECK(A.Define() && B.Define());
    unsigned Calls = 0;
    CHECK(B.Model.Observe("Link",{"Target"},[&](const FReplicationChange& Change)
    {
        ++Calls;
        const auto* Value = Change.New.FindMapValue("Target");
        if (!Value || !Value->IsInt()) return false;
        for (const auto* Map : {&Change.Old,&Change.New})
        {
            const auto* Field = Map->FindMapValue("Target");
            if (Field && Field->AsInt() &&
                !B.Game.GetRegistry().IsAlive(FEntity::Unpack(static_cast<std::uint64_t>(Field->AsInt())))) return false;
        }
        return true;
    }));
    CHECK(A.Start() && B.Start());
    auto& Src = A.Game.GetRegistry();
    auto& Dst = B.Game.GetRegistry();
    const auto One = Src.CreateEntity(FReplicationComponent{1,1},FLink{11});
    const auto Two = Src.CreateEntity(FReplicationComponent{2,1},FLink{22,-1,One});
    Src.GetComponent<FLink>(One)->Target = Two;
    CHECK(A.Send(B,OneRow));
    CHECK(B.Read(1) && !B.Read(1)->Target.IsValid() && !B.Read(2));
    CHECK(B.Link->Dispatch(B.Game) && Calls==1);
    const auto First = B.Model.Resolve(1);
    Dst.GetComponent<FLink>(First)->Local = 67;
    const auto S = A.Scope();
    const auto Version = Dst.GetWriteVersion(), Cursor = Dst.GetLifecycleEventSequence();
    const auto Ack = B.Link->State(S)->Ack();
    const FBytes Previous(Ack.begin(),Ack.end());
    CHECK(A.Link->Publish(A.Game,S,OneRow)==R::Success);
    const auto Packet = A.Link->State(S)->Packet();
    B.Reject = true;
    CHECK(B.Link->Apply(B.Game,S,Packet)==R::Invalid);
    CHECK(!B.Read(2) && !B.Read(1)->Target.IsValid() && Dst.GetEntityCount()==1);
    CHECK(Dst.GetWriteVersion()==Version && Dst.GetLifecycleEventSequence()==Cursor);
    CHECK(std::ranges::equal(B.Link->State(S)->Ack(),Previous) && !B.Model.Stats().PendingChanges);
    B.Reject = false;
    CHECK(B.Link->Apply(B.Game,S,Packet)==R::Success);
    CHECK(A.Link->Confirm(S,B.Link->State(S)->Ack())==R::Success);
    const auto Second = B.Model.Resolve(2);
    CHECK(Second.IsValid() && Second!=Two && B.Read(1)->Target==Second && B.Read(2)->Target==First);
    CHECK(B.Read(1)->Local==67 && B.Model.Stats().PendingChanges==2);
    // Remove the target before delivery. Both the queued snapshots and the
    // currently installed component must be free of the stale local handle.
    CHECK(Src.DestroyEntity(Two) && A.Send(B));
    CHECK(!Dst.IsAlive(Second) && B.Read(1) && !B.Read(1)->Target.IsValid());
    CHECK(B.Link->Dispatch(B.Game) && Calls==3);
    const auto Next = Src.CreateEntity(FReplicationComponent{2,2},FLink{32});
    CHECK(A.Send(B) && B.Read(2) && !B.Read(1)->Target.IsValid());
    Src.GetComponent<FLink>(One)->Target = Next;
    CHECK(A.Send(B) && B.Read(1)->Target==B.Model.Resolve(2) && B.Read(1)->Target!=Second);
    CHECK(B.Link->Close(B.Game,S) && !Dst.GetEntityCount() && !B.Model.Stats().PendingChanges);
    return true;
}

bool Subobjects()
{
    FNode A,B(21),C(22);
    FEntity Root;
    bool Visible = true;
    CHECK(A.Define(true) && B.Define(true) && C.Define(true));
    CHECK(A.Model.SetRelevance([&](const auto&,FEntity E,FReplicationScope S)
    { return S.Observer!=21 || E!=Root || Visible; }));
    CHECK(A.Start() && B.Start() && C.Start(22) && A.Link->Open({A.Scope(22),Role::Publisher}));
    auto& Src = A.Game.GetRegistry();
    Root = Src.CreateEntity(FReplicationComponent{9,1},FLink{90});
    const auto Part = Src.CreateEntity(FReplicationComponent{4,1},FLink{40},FPart{Root});
    const auto Leaf = Src.CreateEntity(FReplicationComponent{1,1},FLink{10},FPart{Part});
    const auto Other = Src.CreateEntity(FReplicationComponent{10,1,21},FLink{100,0,Leaf,Part});
    Src.GetComponent<FLink>(Root)->Target = Other;
    for (int Step=0; Step<20; ++Step)
    {
        CHECK(A.Send(B,OneRow));
        if (B.Read(1)) CHECK(B.Read(4) && B.Read(9) && B.Child(1) && B.Child(1)->Parent==B.Model.Resolve(4));
        if (B.Read(4)) CHECK(B.Read(9) && B.Child(4) && B.Child(4)->Parent==B.Model.Resolve(9));
        if (B.Link->State(A.Scope())->Current().Complete) break;
    }
    CHECK(B.Read(1) && B.Read(10) && B.Read(10)->Target==B.Model.Resolve(1));
    const auto Old = B.Model.Resolve(4);
    CHECK(B.Read(10)->Secret==Old && A.Send(C) && !C.Read(10)->Secret.IsValid());
    Visible = false;
    CHECK(A.Send(B) && !B.Read(1) && !B.Read(4) && !B.Read(9));
    CHECK(B.Read(10) && B.Read(10)->Target==FEntity{} && B.Read(10)->Secret==FEntity{});
    CHECK(!B.Game.GetRegistry().IsAlive(Old));
    CHECK(A.Model.Transfer(Other,22) && A.Send(C) && C.Read(10)->Secret==C.Model.Resolve(4));
    Visible = true;
    CHECK(A.Send(B) && B.Model.Resolve(4)!=Old && B.Child(1)->Parent==B.Model.Resolve(4));
    CHECK(B.Read(10)->Target==B.Model.Resolve(1) && !B.Read(10)->Secret.IsValid());
    CHECK(Src.AddComponent(Root,FPart{Leaf}));
    CHECK(A.Link->Publish(A.Game,A.Scope(),4096)==R::Invalid);
    CHECK(Src.RemoveComponent<FPart>(Root) && Src.DestroyEntity(Root));
    CHECK(A.Send(B) && !B.Read(1) && !B.Read(4) && !B.Read(9) && B.Read(10)->Target==FEntity{});
    Root = Src.CreateEntity(FReplicationComponent{9,2},FLink{99});
    CHECK(A.Send(B) && B.Read(9) && !B.Read(4) && !B.Read(1));
    Src.GetComponent<FPart>(Part)->Parent = Root;
    CHECK(A.Send(B) && B.Child(4)->Parent==B.Model.Resolve(9) && B.Read(10)->Target==B.Model.Resolve(1));
    return true;
}

constexpr std::string_view Script = R"lua(
local M=require("maho")
local Rep=M.NativeComponent("Replication")
local Link=M.Component{Name="Link",Fields={Score=M.Int32(),Target=M.Entity(),Secret=M.Entity()}}
local Part=M.Component{Name="Part",Fields={Parent=M.Entity()}}
M.Replication{Component=Link,Domains={
    {Id=1,Name="State",Fields={"Score",{Name="Target",Reference=M.Reference.Entity}},
        Audience=M.Audience.Relevant,Authority=M.Authority.Server},
    {Id=2,Name="Owner",Fields={{Name="Secret",Reference=M.Reference.Entity}},
        Audience=M.Audience.Owner,Authority=M.Authority.Server}}}
M.Replication{Component=Part,Domains={
    {Id=3,Name="Parent",Fields={{Name="Parent",Reference=M.Reference.Parent}},
        Audience=M.Audience.Relevant,Authority=M.Authority.Server}}}
M.GameplayFeature{Name="Build",Execution=M.Execution.Authority,Write={Link,Part,Rep},Structural=true,
    OnAttach=function(ctx)
        ctx:Spawn{[Rep]={Controller=21},[Link]={Score=1}}
        ctx:Spawn{[Rep]={},[Link]={Score=2},[Part]={}}
    end,
    OnTick=function(ctx)
        local ids={}
        for e,s in ctx:Query(Link) do ids[s.Score]=e end
        local a=ctx:Get(ids[1],Link)
        a.Target=ids[2]
        a.Secret=ids[1]
        ctx:Get(ids[2],Part).Parent=ids[1]
    end}
M.GameplayFeature{Name="View",Execution=M.Execution.Client,Read={Link,Part,Rep},
    OnTick=function(ctx)
        local e=ctx:Resolve(1)
        local a=ctx:Get(e,Link)
        assert(a.Secret==e and ctx:Get(a.Target,Link).Score==2)
        assert(ctx:Get(a.Target,Part).Parent==e)
        ctx:Output(99)
    end}
)lua";

bool Interop(Role NativeRole)
{
    FNode Native(NativeRole==Role::Subscriber ? 21 : 0);
    CHECK(Native.Define(true) && Native.Start());
    FReplicationModel Model(NativeRole==Role::Publisher ? Role::Subscriber : Role::Publisher,21);
    FGameplayScripts Scripts;
    FGame Game;
    auto* Link = Game.AddFeature<FReplicationFeature>(99,Model);
    CHECK(Link && Scripts.BindReplication(Model) && Scripts.Load(GetServiceRegistry(),Script));
    const auto S = Native.Scope();
    CHECK(S.Schema==Model.Schema().Version() && Scripts.Install(Game) && Game.Initialize());
    CHECK(Link->Open({S,Model.Role()}));
    if (NativeRole==Role::Publisher)
    {
        auto& Src = Native.Game.GetRegistry();
        const auto Root = Src.CreateEntity(FReplicationComponent{1,1,21},FLink{1});
        const auto Child = Src.CreateEntity(FReplicationComponent{2,1},FLink{2},FPart{Root});
        *Src.GetComponent<FLink>(Root) = FLink{1,-1,Child,Root};
        CHECK(Native.Link->Publish(Native.Game,S,4096)==R::Success);
        CHECK(Link->Apply(Game,S,Native.Link->State(S)->Packet())==R::Success);
        CHECK(Game.Tick({})==EGameplayTickResult::Success && Scripts.Output().AsInt()==99);
    }
    else
    {
        CHECK(Game.Tick({})==EGameplayTickResult::Success && Link->Publish(Game,S,4096)==R::Success);
        CHECK(Native.Link->Apply(Native.Game,S,Link->State(S)->Packet())==R::Success);
        auto& Dst = Native.Game.GetRegistry();
        const auto First = std::uint64_t{1}<<63;
        CHECK(Native.Read(First) && Native.Read(First+1));
        const auto Id = Native.Read(First)->Score==1 ? First : First+1;
        const auto* Root = Native.Read(Id);
        CHECK(Root && Root->Secret==Native.Model.Resolve(Id));
        const auto* Child = Dst.GetComponentConst<FLink>(Root->Target);
        const auto* Part = Dst.GetComponentConst<FPart>(Root->Target);
        CHECK(Child && Part && Child->Score==2 && Part->Parent==Root->Secret);
    }
    return Scripts.Error().empty();
}

bool OldIdentities()
{
    FNode B(21);
    CHECK(B.Define() && B.Start());
    const auto S = B.Scope();
    FGame Raw;
    auto* Tx = Raw.AddFeature<FReplicationFeature>(S.World);
    CHECK(Tx && Raw.Initialize() && Tx->Open({S,Role::Publisher}));
    auto Send = [&](std::vector<FReplicationRecord> Records, R Expected, std::size_t Budget=4096)
    {
        CHECK(Tx->Publish(Raw,S,Budget,[&](const auto&,auto){return Records;},true)==R::Success);
        return B.Link->Apply(B.Game,S,Tx->State(S)->Packet())==Expected;
    };
    FReplicationRecord Source{{1,1,1},{}}, Target{{2,1,1},{}}, Private{{1,1,2},{},1};
    FLink Link{123,0,{4,1},{4,1}}, Empty{};
    const auto Identify = [](FEntity){return FReplicationObject{2,1};};
    CHECK(B.Model.Schema().Encode(1,&Link,Source.Payload,Identify));
    CHECK(B.Model.Schema().Encode(1,&Empty,Target.Payload));
    CHECK(B.Model.Schema().Encode(2,&Link,Private.Payload,Identify));
    CHECK(Send({Source,Private},R::Success,OneRow) && !B.Read(1));
    CHECK(Send({Source,Private},R::Invalid) && !B.Read(1));
    CHECK(Send({Source,Target},R::Success) && B.Read(1)->Target==B.Model.Resolve(2));
    const auto First = B.Model.Resolve(2);
    Target.Key.Generation = 2;
    CHECK(Send({Source,Target},R::Success) && !B.Read(1)->Target.IsValid());
    CHECK(!B.Game.GetRegistry().IsAlive(First) && B.Model.Resolve(2)!=First);
    CHECK(Send({Source},R::Success) && !B.Read(2));
    Target.Key.Generation = 1;
    CHECK(Send({Source,Target},R::Invalid) && !B.Read(2));
    Target.Key.Generation = 2;
    auto Broken = Source;
    std::fill(Broken.Payload.end()-4,Broken.Payload.end(),std::byte{});
    CHECK(Send({Broken,Target},R::Invalid) && !B.Read(2) && B.Read(1)->Score==123);
    Broken.Payload[12] |= std::byte{0x80};
    Broken.Payload.back() = std::byte{2};
    CHECK(Send({Broken},R::Invalid) && !B.Read(1)->Target.IsValid());
    CHECK(Send({Source,Target},R::Success) && !B.Read(1)->Target.IsValid());
    return true;
}

bool BadParents()
{
    FNode B(21);
    CHECK(B.Define(true) && B.Start());
    const auto S = B.Scope();
    FGame Raw;
    auto* Tx = Raw.AddFeature<FReplicationFeature>(S.World);
    CHECK(Tx && Raw.Initialize() && Tx->Open({S,Role::Publisher}));
    auto Reject = [&](std::vector<FReplicationRecord> Records, std::size_t Budget=4096)
    {
        CHECK(Tx->Publish(Raw,S,Budget,[&](const auto&,auto){return Records;},true)==R::Success);
        CHECK(B.Link->Apply(B.Game,S,Tx->State(S)->Packet())==R::Invalid);
        return !B.Game.GetRegistry().GetEntityCount() && !B.Link->State(S)->Current().Sequence;
    };
    FReplicationRecord A{{1,1,3},{}}, C{{2,1,3},{}}, Marker{{1,1,UINT32_MAX-1},{}};
    FPart Parent{{42,3}};
    CHECK(B.Model.Schema().Encode(3,&Parent,A.Payload,[](FEntity){return FReplicationObject{2,1};}));
    CHECK(B.Model.Schema().Encode(3,&Parent,C.Payload,[](FEntity){return FReplicationObject{1,1};}));
    CHECK(Reject({A}) && Reject({A,C}) && Reject({A,Marker}));
    FReplicationRecord Hidden{{1,1,1},{std::byte{1}},100};
    CHECK(Reject({Hidden,C},OneRow));
    return true;
}

bool BatchResolution()
{
    FNode A;
    CHECK(A.Define() && A.Start());
    auto& Registry = A.Game.GetRegistry();
    const auto Target = Registry.CreateEntity(FLink{10});
    const auto Borrowed = Registry.CreateEntity(FLink{20});
    const auto UnderTest = Registry.GetComponentConst<FLink>(Borrowed);
    const auto Bytes = std::as_bytes(std::span(UnderTest,1));
    bool Reject = true;
    const auto Resolve = [](void* Fail, std::span<const FEntity> Ids, std::span<std::byte> Row) noexcept
    {
        if (Ids.size()!=3 || Ids[1].IsValid() || !Ids[2].IsValid() || Row.size()!=sizeof(FLink)) return false;
        FLink Value;
        std::memcpy(&Value,Row.data(),sizeof(Value));
        if (Value.Score!=20 || Value.Target.IsValid()) return false;
        Value.Target = Fail ? Ids[0] : Ids[2];
        std::memcpy(Row.data(),&Value,sizeof(Value));
        return !Fail || !*static_cast<bool*>(Fail);
    };
    const FEcsComponentWrite Update[]{ {MakeComponentDesc<FLink>(),Bytes,Resolve} };
    const FEcsComponentWrite Create[]{ {MakeComponentDesc<FLink>(),Bytes,Resolve,&Reject} };
    const FEcsEntityEdit Edits[]{ {Target,Update}, {Borrowed,{},{},true}, {{},Create} };
    FEntity Output[]{Borrowed,Borrowed,Borrowed};
    const auto Version = Registry.GetWriteVersion(), Events = Registry.GetLifecycleEventSequence();
    CHECK(!Registry.ApplyBatchRaw(Edits,Output));
    CHECK(Registry.GetWriteVersion()==Version && Registry.GetLifecycleEventSequence()==Events);
    CHECK(Registry.GetComponentConst<FLink>(Target)->Score==10 && !UnderTest->Target.IsValid());
    CHECK(std::ranges::all_of(Output,[&](auto E){return E==Borrowed;}));
    Reject = false;
    CHECK(Registry.ApplyBatchRaw(Edits,Output) && Output[0]==Target && !Output[1].IsValid());
    CHECK(!Registry.IsAlive(Borrowed) && Registry.GetComponentConst<FLink>(Target)->Target==Output[2]);
    CHECK(Registry.GetComponentConst<FLink>(Output[2])->Target==Target);
    return true;
}

bool DeepChain()
{
    FNode A,B(21);
    CHECK(A.Define(true) && B.Define(true) && A.Start() && B.Start());
    auto& Registry = A.Game.GetRegistry();
    constexpr unsigned Count = 1200;
    FEntity Parent;
    for (unsigned I=Count; I; --I)
    {
        Parent = Registry.CreateEntity(FReplicationComponent{I,1},FPart{Parent});
        CHECK(Parent.IsValid());
    }
    CHECK(A.Send(B,65536) && B.Game.GetRegistry().GetEntityCount()==Count);
    for (unsigned I=1; I<Count; ++I)
        CHECK(B.Child(I) && B.Child(I)->Parent==B.Model.Resolve(I+1));
    CHECK(Registry.DestroyEntity(A.Model.Resolve(Count)) && A.Send(B,65536));
    CHECK(B.Game.GetRegistry().GetEntityCount()==0);
    return true;
}

class FTest final : public FEngineBase
{
    int OnRun() override
    {
        return Codec() && BatchResolution() && LateTarget() && Subobjects() && DeepChain() &&
            OldIdentities() && BadParents() && Interop(Role::Publisher) && Interop(Role::Subscriber) ? 0 : 1;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FTest)
