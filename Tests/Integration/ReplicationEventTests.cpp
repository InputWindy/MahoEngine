// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplaySchema/GameplayFields.h>
#include <ReplicationFeature/ReplicationFeature.h>
#include <cstdio>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using Role = EReplicationRole;
using D = EReplicationDirection;
using C = ECommandResult;
using R = EReplicationResult;
using ValueType = FGameplayValue;
using Game = TGameplayFramework<ESpaceDimType::Space3D>;

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr,"Event %d: %s\n", \
    __LINE__, #__VA_ARGS__); return false; } } while (false)

struct FTag { std::int32_t Value = 42; };

struct FWorld
{
    FReplicationScope S;
    std::vector<std::int64_t> Seen;
    FReplicationModel Model;
    Game World;
    FReplicationFeature* Feature = World.AddFeature<FReplicationFeature>(1, Model);
    explicit FWorld(std::uint64_t Id) : S{1, 2, Id}, Model(Id ? Role::Subscriber : Role::Publisher, Id) {}

    bool Start(const FGameplaySchema& Tag, std::uint32_t Grace = 64)
    {
        auto& Schema = Model.Schema();
        CHECK(Feature && Schema.AddDomain({1,"State",&Tag,{{"Value"}}}));
        const auto Add = [&](unsigned Id, const char* Name, D Direction)
        {
            return Schema.AddCommand({Id,Name,1,{{"Value",EGameplayScalar::Int32}},Direction});
        };
        CHECK(Add(2,"Use",D::OwnerToAuthority) && Add(3,"Private",D::AuthorityToOwner) &&
            Add(4,"Whisper",D::AuthorityToObserver) && Add(5,"Effect",D::AuthorityToRelevant) && Schema.Seal());
        S.Schema = Schema.Version();
        if (S.Observer)
        {
            const auto Handle = [this](const FReplicationEvent& E)
            {
                const auto* Value = E.Data.FindMapValue("Value");
                if (!Value || !E.BaselineStep || E.Entity != Model.Resolve(37)) return false;
                Seen.push_back(Value->AsInt());
                return true;
            };
            CHECK(!Model.OnEvent("Use",Handle));
            CHECK(Model.OnEvent("Private",Handle) && Model.OnEvent("Whisper",Handle) && Model.OnEvent("Effect",Handle));
        }
        else CHECK(!Model.Handle("Private",[](const auto&){return EReplicationDecision::Accept;}));
        CHECK(World.Initialize());
        return !S.Observer || Feature->Open({S,Role::Subscriber,{}, {2}, Grace});
    }
};

bool Verify()
{
    auto Type = FGameplaySchema::Native<FTag>("Tag",{GameplayFields::Input<FTag>("Value",&FTag::Value)},true);
    std::uint64_t Excluded = 0, Revision = 1;
    FEntity E;
    FWorld A(0), B(4), C2(7);
    auto& M = A.Model;
    CHECK(M.SetRelevance([&](const auto&,FEntity,FReplicationScope S){return S.Observer != Excluded;}));
    CHECK(M.SetCandidates([&](auto){return FReplicationGroup{1,Revision};},
        [&](const auto&,auto,auto& Entities){ Entities.push_back(E); return true; }));
    CHECK(Type && A.Start(*Type) && B.Start(*Type) && C2.Start(*Type));
    auto& Host = *A.Feature;
    E = A.World.GetRegistry().CreateEntity(FReplicationComponent{37,1,4,1},FTag{});
    CHECK(E.IsValid() && A.World.Tick({.DeltaTime=1./60})==EGameplayTickResult::Success);
    const auto Data = [](int I){return ValueType::MakeMap({{"Value",ValueType::MakeInt(I)}});};
    for (auto* Peer : {&B,&C2})
    {
        const auto S = Peer->S;
        CHECK(Host.Open({S,Role::Publisher,{}, {2}}));
        CHECK(Host.Publish(A.World,S,4096)==R::Success);
        CHECK(Peer->Feature->Apply(Peer->World,S,Host.State(S)->Packet())==R::Success);
        CHECK(M.Emit(E,"Whisper",Data(1),S.Observer).Result==C::WrongScope);
        CHECK(Host.Confirm(S,Peer->Feature->State(S)->Ack())==R::Success);
    }
    auto& Dest = *B.Feature;
    auto S = B.S;
    CHECK(B.Model.Emit(B.Model.Resolve(37),"Effect",Data(1)).Result==C::WrongScope);
    CHECK(B.Model.Submit(B.Model.Resolve(37),"Effect",Data(1))!=C::Success);
    CHECK(M.Emit(E,"Whisper",Data(1)).Result==C::Invalid && M.Emit(E,"Use",Data(1)).Result==C::Invalid);
    CHECK(M.Emit(E,"Private",Data(1),7).Result==C::Invalid && M.Emit(E,"Effect",ValueType{}).Result==C::Invalid);
    CHECK(M.Emit(E,"Whisper",Data(1),7).Recipients==1 && M.Emit(E,"Effect",Data(2)).Recipients==2);
    // B is inserted first. Roll it back when C2 is full, preserving sequence 2.
    CHECK(M.Emit(E,"Effect",Data(3)).Result==C::WindowFull && Host.Events(S).Pending==1);
    CHECK(M.Emit(E,"Private",Data(4)).Recipients==1 && Host.Events(S).Pending==2);
    std::span<const std::byte> First, Second, Old, Cancel;
    CHECK(Host.PrepareEvent(A.World,S,0,First)==R::Success);
    CHECK(Host.PrepareEvent(A.World,S,1,Second)==R::Success);
    CHECK(First.size()>KCommandHeaderBytes && Second.size()==First.size());
    CHECK(Host.ReceiveCommand(S,First)==C::Invalid && Dest.ReceiveEvent(S,First.first(33))==C::Invalid);
    CHECK(C2.Feature->ReceiveEvent(C2.S,First)==C::WrongScope);
    CHECK(Dest.ReceiveEvent(S,Second)==C::Success && Dest.Dispatch(B.World) && B.Seen.empty());
    CHECK(Dest.ReceiveEvent(S,First)==C::Success && Dest.ReceiveEvent(S,First)==C::Duplicate);
    // Already received both messages. A sliced full rebuild must neither
    // acknowledge nor invoke callbacks while only control state is present.
    constexpr auto OnlyGrant = KReplicationHeaderBytes + KReplicationOperationBytes + 8;
    for (const bool Restart : {true,false})
    {
        CHECK(Host.Publish(A.World,S,Restart ? OnlyGrant : 4096,nullptr,Restart)==R::Success);
        CHECK(Dest.Apply(B.World,S,Host.State(S)->Packet())==R::Success);
        CHECK(Host.Confirm(S,Dest.State(S)->Ack())==R::Success);
        if (Restart)
        {
            CHECK(!Dest.State(S)->Current().Complete && Dest.Dispatch(B.World));
            CHECK(B.Seen.empty() && !Dest.ReceivedEvents(S)->Decided());
        }
    }
    CHECK(Dest.Dispatch(B.World) && Dest.Dispatch(B.World) && B.Seen==std::vector<std::int64_t>{2,4});
    CHECK(Dest.ReceiveEvent(S,First)==C::Stale);
    FCommandDecisions Result;
    const auto Ack = Dest.ReceivedEvents(S)->Receipt();
    CHECK(Dest.ConfirmCommands(S,Ack,Result)==C::Invalid);
    CHECK(Host.ConfirmEvents(S,Ack,Result)==C::Success && Result.Accepted(1) && Result.Accepted(2));
    CHECK(Host.ConfirmEvents(S,Ack,Result)==C::Duplicate);
    CHECK(M.Emit(E,"Private",Data(5)).Recipients==1);
    CHECK(Host.PrepareEvent(A.World,S,0,Old)==R::Success);
    std::vector<std::byte> Copy(Old.begin(),Old.end());
    CHECK(Dest.ReceiveEvent(S,Copy)==C::Success);
    CHECK(M.Transfer(E,7) && M.Transfer(E,4));
    CHECK(Host.PrepareEvent(A.World,S,0,Cancel)==R::Success);
    CHECK(Cancel.size()==KCommandHeaderBytes && Dest.ReceiveEvent(S,Cancel)==C::Success);
    CHECK(Dest.ReceiveEvent(S,Copy)==C::Conflict && Dest.Dispatch(B.World) && B.Seen.size()==2);
    CHECK(Host.ConfirmEvents(S,Dest.ReceivedEvents(S)->Receipt(),Result)==C::Success && !Result.Accepted(3));
    Excluded = 7;
    CHECK(M.Emit(E,"Effect",Data(6)).Recipients==1);
    CHECK(Host.PrepareEvent(A.World,C2.S,0,Cancel)==R::Success && Cancel.size()==KCommandHeaderBytes);
    CHECK(M.Emit(E,"Whisper",Data(7),7).Result==C::WrongScope);
    ++Revision;
    CHECK(!M.Emit(E,"Effect",Data(7)).Recipients && Host.PrepareEvent(A.World,S,0,Cancel)==R::Success && Cancel.size()==KCommandHeaderBytes);
    CHECK(Host.Close(A.World,S) && !Host.Events(S).Pending && Dest.Close(B.World,S));
    ++S.Epoch;
    CHECK(Host.Open({S,Role::Publisher}) && Dest.Open({S,Role::Subscriber}));
    CHECK(!Host.Events(S).Confirmed && Dest.ReceiveEvent(S,Copy)==C::WrongScope);
    return true;
}

bool Waiting(bool Replace)
{
    auto Type = FGameplaySchema::Native<FTag>("Tag",{GameplayFields::Input<FTag>("Value",&FTag::Value)},true);
    FWorld A(0), B(4);
    CHECK(Type && A.Start(*Type) && B.Start(*Type,1));
    auto& W = A.World.GetRegistry();
    auto E = W.CreateEntity(FReplicationComponent{37,1,4,1},FTag{});
    auto S = B.S;
    CHECK(E.IsValid() && A.Feature->Open({S,Role::Publisher}));
    auto Publish = [&](std::size_t Budget)
    {
        return A.World.Tick({.DeltaTime=1./60})==EGameplayTickResult::Success &&
            A.Feature->Publish(A.World,S,Budget,nullptr,true)==R::Success &&
            B.Feature->Apply(B.World,S,A.Feature->State(S)->Packet())==R::Success &&
            A.Feature->Confirm(S,B.Feature->State(S)->Ack())==R::Success;
    };
    CHECK(Publish(4096));
    auto Data = ValueType::MakeMap({{"Value",ValueType::MakeInt(3)}});
    std::span<const std::byte> Bytes;
    CHECK(A.Model.Emit(E,"Effect",Data).Recipients==1);
    CHECK(A.Feature->PrepareEvent(A.World,S,0,Bytes)==R::Success && B.Feature->ReceiveEvent(S,Bytes)==C::Success);
    if (Replace)
    {
        CHECK(W.DestroyEntity(E));
        CHECK(W.CreateEntity(FReplicationComponent{37,2,4,1},FTag{}).IsValid());
    }
    constexpr auto OnlyGrant = KReplicationHeaderBytes + KReplicationOperationBytes + 8;
    CHECK(Publish(OnlyGrant) && !B.Feature->State(S)->Current().Complete);
    CHECK(B.Feature->Dispatch(B.World) && B.Seen.empty());
    if (!Replace)
    {
        CHECK(!B.Feature->ReceivedEvents(S)->Decided() && B.Feature->Dispatch(B.World));
        CHECK(!B.Feature->ReceivedEvents(S)->Decided() && Publish(OnlyGrant) && B.Feature->Dispatch(B.World));
    }
    FCommandDecisions Result;
    CHECK(A.Feature->ConfirmEvents(S,B.Feature->ReceivedEvents(S)->Receipt(),Result)==C::Success &&
        Result.Last==1 && !Result.Accepted(1) && B.Seen.empty());
    return true;
}

bool Moved()
{
    auto Type = FGameplaySchema::Native<FTag>("Tag",{GameplayFields::Input<FTag>("Value",&FTag::Value)},true);
    FEntity E;
    bool Inside = true;
    int Calls = 0;
    FWorld A(0), B(4), Other(7);
    auto& M = A.Model;
    CHECK(M.SetCandidates([](auto){return FReplicationGroup{1,1};},
        [&](const auto&,auto,auto& List){if (Inside) List.push_back(E); return true;}));
    CHECK(Type && A.Feature && B.Start(*Type) && Other.Start(*Type));
    auto& Schema = M.Schema();
    for (const auto& Domain : B.Model.Schema().Domains()) CHECK(Schema.AddDomain(Domain));
    for (const auto& Message : B.Model.Schema().Commands()) CHECK(Schema.AddCommand(Message));
    CHECK(Schema.Seal() && M.Handle("Use",[&](const auto&){++Calls;return EReplicationDecision::Accept;}));
    CHECK(A.World.Initialize());
    auto& Host = *A.Feature;
    auto& W = A.World.GetRegistry();
    E = W.CreateEntity(FReplicationComponent{37,1,4,1},FTag{});
    CHECK(E.IsValid() && A.World.Tick({})==EGameplayTickResult::Success);
    for (auto* Peer : {&Other,&B})
    {
        auto S = Peer->S;
        CHECK(Host.Open({S,Role::Publisher}) && Host.Publish(A.World,S,4096)==R::Success);
        CHECK(Peer->Feature->Apply(Peer->World,S,Host.State(S)->Packet())==R::Success);
        CHECK(Host.Confirm(S,Peer->Feature->State(S)->Ack())==R::Success);
    }
    auto Data = ValueType::MakeMap({{"Value",ValueType::MakeInt(3)}});
    CHECK(M.Emit(E,"Private",Data).Recipients==1 && B.Model.Submit(B.Model.Resolve(37),"Use",Data)==C::Success);
    CHECK(Host.ReceiveCommand(B.S,B.Feature->Commands(B.S)->Packet())==C::Success);
    Inside = false;
    CHECK(W.GetComponent<FReplicationComponent>(E) && A.World.Tick({})==EGameplayTickResult::Success);
    CHECK(M.Emit(E,"Private",Data).Result==C::WrongScope);
    CHECK(Host.Publish(A.World,Other.S,4096)==R::Success);
    CHECK(Host.DecideNext(A.World,B.S) && !Calls && M.Emit(E,"Private",Data).Result==C::WrongScope);
    std::span<const std::byte> Cancel;
    CHECK(Host.PrepareEvent(A.World,B.S,0,Cancel)==R::Success && Cancel.size()==KCommandHeaderBytes);
    return true;
}

struct FTest final : FEngineBase { int OnRun() override { return Verify() && Waiting(true) && Waiting(false) && Moved() ? 0 : 1; } };
}
MAHO_IMPLEMENT_ENGINE(FTest)
