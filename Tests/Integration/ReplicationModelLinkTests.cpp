// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplaySchema/GameplayFields.h>
#include <ReplicationNetwork/EndpointLink.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using namespace std::chrono_literals;
using FGame = TGameplayFramework<ESpaceDimType::Space2D>;
using Value = FGameplayValue;
using C = ECommandResult;
using R = EReplicationResult;
using N = ENetworkResult;
using E = ENetworkEvent;
using Role = EReplicationRole;

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "Model link %d: %s\n", \
    __LINE__, #__VA_ARGS__); return false; } } while (false)

struct FShip
{
    std::int32_t Hull = 100;
    std::int32_t Cargo = -1;
    std::int32_t Beacon = -1;
    std::int32_t Local = 0;
};
struct FSelection { int Color; };

struct FPeers
{
    static constexpr std::uint64_t Object = 701;
    FReplicationScope Scope{41, 1, 31};
    std::unique_ptr<FGameplaySchema> Type;
    unsigned Calls = 0, Changes = 0, Alerts = 0;
    std::uint64_t Decided = 0;
    bool Accepted = false;
    FEntity Ship{};
    FReplicationModel Authority{Role::Publisher};
    FReplicationModel Replica{Role::Subscriber, Scope.Observer};
    FGame A, B;
    FReplicationFeature* Source = A.AddFeature<FReplicationFeature>(Scope.World, Authority);
    FReplicationFeature* Dest = B.AddFeature<FReplicationFeature>(Scope.World, Replica);
    TServiceLease<INetwork> Network = GetService<INetwork>();
    std::unique_ptr<INetworkEndpoint> Tx, Rx;
    FConnectionId Server{}, Client{};
    std::optional<FReplicationLink> Publish, Subscribe;

    bool Wait(INetworkEndpoint& Endpoint, FNetworkEvent& Event, E Expected = E::Message)
    {
        const auto End = std::chrono::steady_clock::now() + 3s;
        do
        {
            CHECK(Tx->Pump() == N::Ok && Rx->Pump() == N::Ok);
            if (Endpoint.PollEvent(Event)) { return Event.Type == Expected; }
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < End);
        return false;
    }

    bool Connect()
    {
        const auto Previous = Client;
        FNetworkEvent Event;
        if (Previous)
        {
            Subscribe.reset();
            Publish.reset();
            CHECK(Rx->Disconnect(Previous) == N::Ok);
            CHECK(Wait(*Rx, Event, E::Disconnected) && Event.Connection == Previous);
            CHECK(Wait(*Tx, Event, E::Disconnected) && Event.Connection == Server);
        }
        CHECK(Rx->Connect(Tx->LocalAddress(), Client) == N::Ok && Client != Previous);
        CHECK(Wait(*Tx, Event, E::Connected) && Event.Connection != Server);
        Server = Event.Connection;
        CHECK(Wait(*Rx, Event, E::Connected) && Event.Connection == Client);
        Publish.emplace(*Source, Scope, FEndpointRoute{Server});
        Subscribe.emplace(*Dest, Scope, FEndpointRoute{Client});
        return Publish->NeedsPublication();
    }

    bool Start()
    {
        using Audience = EReplicationAudience;
        using GameplayFields::Input;
        Type = FGameplaySchema::Native<FShip>("Ship", {
            Input<FShip>("Hull", &FShip::Hull), Input<FShip>("Cargo", &FShip::Cargo),
            Input<FShip>("Beacon", &FShip::Beacon), Input<FShip>("Local", &FShip::Local)
        }, true);
        CHECK(Type && Source && Dest && Network);
        for (auto* Model : {&Authority, &Replica})
        {
            auto& Schema = Model->Schema();
            CHECK(Schema.AddDomain({1, "Public", Type.get(), {{"Hull"}}}));
            CHECK(Schema.AddDomain({2, "Private", Type.get(), {{"Cargo"}}, Audience::Owner}));
            CHECK(Schema.AddDomain({3, "Traffic", Type.get(), {{"Beacon"}}, Audience::NonOwnerRelevant}));
            CHECK(Schema.AddCommand({4, "Hit", 1, {{"Amount", EGameplayScalar::Int32}}}));
            CHECK(Schema.AddCommand({5, "Alert", 1, {{"Code", EGameplayScalar::Int32}},
                EReplicationDirection::AuthorityToOwner}) && Schema.Seal());
        }
        Scope.Schema = Authority.Schema().Version();
        CHECK(Replica.OnEvent("Alert", [this](const FReplicationEvent& Message)
        {
            const auto* Code = Message.Data.FindMapValue("Code");
            return Code && Code->AsInt() == 5 && Message.Entity == Replica.Resolve(Object) &&
                Message.Sequence == ++Alerts;
        }));
        CHECK(Authority.Handle("Hit", [this](const FReplicationInvocation& Cmd)
        {
            ++Calls;
            const auto* Amount = Cmd.Data.FindMapValue("Amount");
            const auto* State = Cmd.Registry.GetComponentConst<FShip>(Cmd.Entity);
            if (!Amount || !State || Cmd.Entity != Ship || Cmd.Sender != Scope.Observer ||
                !Cmd.Set(Ship, *Type, "Hull", Value::MakeInt(State->Hull - Amount->AsInt())))
                return EReplicationDecision::Reject;
            return Amount->AsInt() > 10 ? EReplicationDecision::Reject : EReplicationDecision::Accept;
        }));
        CHECK(Replica.Observe("Ship", {"Hull"}, [this](const FReplicationChange& Change)
        {
            ++Changes;
            const auto* State = B.GetRegistry().GetComponentConst<FShip>(Change.Entity);
            const auto* Hull = Change.New.FindMapValue("Hull");
            return State && Hull && Hull->AsInt() == State->Hull && !Change.New.FindMapValue("Cargo");
        }));
        CHECK(Replica.OnDecision([this](std::uint64_t Sequence, bool Result)
        {
            Accepted = Result;
            return Sequence == ++Decided;
        }));
        CHECK(A.Initialize() && B.Initialize());
        CHECK(Source->Open({Scope, Role::Publisher}) && Dest->Open({Scope, Role::Subscriber}));
        Ship = A.GetRegistry().CreateEntity(FReplicationComponent{Object, 1, Scope.Observer, 1}, FShip{90, 7, 23, 44});
        Tx = Network->CreateEndpoint();
        Rx = Network->CreateEndpoint();
        CHECK(Ship.IsValid() && Tx && Rx && Tx->Listen(HAL::FEndpoint::Loopback(HAL::EIPFamily::IPv4)) == N::Ok);
        return Connect();
    }

    bool Sync(bool RequireFull = false)
    {
        const auto Before = Changes;
        CHECK(A.Tick({.DeltaTime = 1. / 30}) == EGameplayTickResult::Success);
        const auto Sent = Publish->Publish(*Tx, A, 4096);
        CHECK(Sent.Accepted() && Sent.State == R::Success);
        FNetworkEvent Event;
        CHECK(Wait(*Rx, Event));
        const auto Applied = Subscribe->Receive(Event, B);
        CHECK(Applied.Accepted() && Applied.State == R::Success);
        CHECK(Subscribe->Receive(Event, B).State == R::Duplicate && Changes == Before);
        const auto Current = Dest->State(Scope)->Current();
        CHECK(Current.Complete && (!RequireFull || Current.Full));
        CHECK(Subscribe->Flush(*Rx, 1) == N::Ok && Wait(*Tx, Event));
        CHECK(Publish->Receive(Event).Accepted() && !Source->State(Scope)->Outstanding());
        return Dest->Dispatch(B) && Dest->Dispatch(B);
    }

    bool SendCommand(FEntity Target, int Amount)
    {
        CHECK(Replica.Submit(Target, "Hit", Value::MakeMap({{"Amount", Value::MakeInt(Amount)}})) == C::Success);
        FNetworkEvent Event;
        CHECK(Subscribe->Flush(*Rx, 1) == N::Ok && Wait(*Tx, Event));
        CHECK(Publish->Receive(Event).Command == C::Success);
        CHECK(Publish->Receive(Event).Command == C::Duplicate && Source->Received(Scope)->Pending() == 1);
        return true;
    }

    bool Receipt(std::uint64_t Sequence, bool Expected)
    {
        FNetworkEvent Event;
        CHECK(Publish->Flush(*Tx, 1) == N::Ok && Wait(*Rx, Event));
        const auto Received = Subscribe->Receive(Event, B);
        CHECK(Received.Accepted() && Received.Decisions.First == Sequence && Received.Decisions.Last == Sequence);
        CHECK(Received.Decisions.Accepted(Sequence) == Expected && Dest->Commands(Scope)->Pending() == 0);
        CHECK(Subscribe->Receive(Event, B).Command == C::Duplicate && Decided == Sequence - 1);
        CHECK(Dest->Dispatch(B) && Dest->Dispatch(B) && Decided == Sequence && Accepted == Expected);
        return true;
    }

    bool Run()
    {
        CHECK(Start() && Sync(true) && Changes == 1);
        const auto Copy = Replica.Resolve(Object);
        const auto* State = B.GetRegistry().GetComponentConst<FShip>(Copy);
        CHECK(State && Replica.IsOwner(Copy) && State->Hull == 90 && State->Cargo == 7);
        CHECK(State->Beacon == -1 && State->Local == 0);
        CHECK(!Replica.Write(Copy, *Type, 0, Value::MakeInt(0)) && Replica.Write(Copy, *Type, 3, Value::MakeInt(77)));
        CHECK(B.GetRegistry().AddComponent(Copy, FSelection{5}));

        // A reconnect loses the in-flight packet but preserves its journal.
        CHECK(Authority.Emit(Ship, "Alert", Value::MakeMap({{"Code", Value::MakeInt(5)}})).Recipients == 1);
        FNetworkEvent Lost, Alert, Ack;
        CHECK(Publish->FlushEvents(*Tx, A, 1) == N::Ok && Wait(*Rx, Lost));
        CHECK(Connect() && Sync(true) && Subscribe->Receive(Lost, B).Transport == N::InvalidArgument);
        const auto Progress = Publish->AdvancePublisher(*Tx, A, 4096);
        CHECK(Progress.Events == N::Ok && Progress.Image.Accepted() && Wait(*Rx, Alert));
        CHECK(Subscribe->Receive(Alert, B).Command == C::Success && Alerts == 0);
        CHECK(Subscribe->Receive(Alert, B).Command == C::Duplicate && Dest->Dispatch(B) && Alerts == 1);
        CHECK(Subscribe->Flush(*Rx, 1) == N::Ok && Wait(*Tx, Ack));
        CHECK(Publish->Receive(Ack).Decisions.Accepted(1) && !Source->Events(Scope).Pending);
        CHECK(Publish->Receive(Ack).Command == C::Duplicate && Dest->Dispatch(B) && Alerts == 1);

        // The authority commits once. Hold its decision outside the old TCP
        // route, withdraw the grant, and reconnect with both journals intact.
        CHECK(SendCommand(Copy, 7) && Source->DecideNext(A, Scope) && Calls == 1);
        FNetworkEvent Delayed;
        CHECK(Publish->Flush(*Tx, 1) == N::Ok && Wait(*Rx, Delayed));
        CHECK(Dest->Commands(Scope)->Pending() == 1 && Decided == 0);
        State = B.GetRegistry().GetComponentConst<FShip>(Copy);
        CHECK(State && State->Hull == 90);
        CHECK(Authority.Transfer(Ship, 90) && Connect());
        CHECK(Subscribe->Receive(Delayed, B).Transport == N::InvalidArgument);
        CHECK(Sync(true) && Changes == 2 && Replica.Resolve(Object) == Copy && !Replica.IsOwner(Copy));
        State = B.GetRegistry().GetComponentConst<FShip>(Copy);
        const auto* Selected = B.GetRegistry().GetComponentConst<FSelection>(Copy);
        CHECK(State && State->Hull == 83 && State->Cargo == -1 && State->Beacon == 23);
        CHECK(State->Local == 77 && Selected && Selected->Color == 5);
        CHECK(Replica.Submit(Copy, "Hit", Value::MakeMap({{"Amount", Value::MakeInt(3)}})) == C::WrongScope);
        FNetworkEvent Retry;
        CHECK(Subscribe->Flush(*Rx, 1) == N::Ok && Wait(*Tx, Retry));
        // The new link also retries the last event ACK. A one-message
        // budget must make progress on both the receipt and command.
        CHECK(Publish->Receive(Retry).Command == C::Duplicate);
        CHECK(Subscribe->Flush(*Rx, 1) == N::Ok && Wait(*Tx, Retry));
        CHECK(Publish->Receive(Retry).Command == C::Stale && !Source->DecideNext(A, Scope));
        CHECK(Receipt(1, true) && Calls == 1);

        // Same controller again, different grant. The input already in the
        // inbox must fail before running the handler, even after re-grant.
        CHECK(Authority.Transfer(Ship, Scope.Observer) && Sync() && Replica.IsOwner(Copy));
        State = B.GetRegistry().GetComponentConst<FShip>(Copy);
        CHECK(State && State->Cargo == 7 && State->Beacon == -1 && State->Local == 77);
        CHECK(SendCommand(Copy, 6) && Authority.Transfer(Ship, 90) && Authority.Transfer(Ship, Scope.Observer));
        CHECK(Source->DecideNext(A, Scope) && Calls == 1 && Receipt(2, false));
        CHECK(Sync() && Changes == 2);
        // A business rejection drops staged writes. The following command
        // sees the last committed hull and reaches the replica via a delta.
        CHECK(SendCommand(Copy, 12) && Source->DecideNext(A, Scope) && Receipt(3, false));
        CHECK(SendCommand(Copy, 3) && Source->DecideNext(A, Scope) && Receipt(4, true) && Calls == 3);
        CHECK(Sync() && Changes == 3 && !Dest->State(Scope)->Current().Full);
        State = B.GetRegistry().GetComponentConst<FShip>(Copy);
        CHECK(State && State->Hull == 80 && State->Local == 77);

        // Preserve the observer, object number and grant. Generation alone
        // must keep this pending input away from the replacement entity.
        CHECK(SendCommand(Copy, 2));
        const auto* Previous = A.GetRegistry().GetComponentConst<FReplicationComponent>(Ship);
        CHECK(Previous);
        const auto Grant = Previous->AuthorityEpoch;
        CHECK(A.GetRegistry().DestroyEntity(Ship));
        Ship = A.GetRegistry().CreateEntity(FReplicationComponent{Object, 2, Scope.Observer, Grant}, FShip{61, 2, 31, 9});
        CHECK(Ship.IsValid() && Sync() && Changes == 4);
        const auto Fresh = Replica.Resolve(Object);
        CHECK(Fresh.IsValid() && Fresh != Copy && !B.GetRegistry().IsAlive(Copy));
        State = B.GetRegistry().GetComponentConst<FShip>(Fresh);
        CHECK(State && State->Hull == 61 && State->Local == 0 && !B.GetRegistry().HasComponent<FSelection>(Fresh));
        CHECK(Source->DecideNext(A, Scope) && Calls == 3 && Receipt(5, false));
        CHECK(A.GetRegistry().DestroyEntity(Ship) && Sync());
        CHECK(!Replica.Resolve(Object).IsValid() && !B.GetRegistry().IsAlive(Fresh));
        return true;
    }
};

struct FTest final : FEngineBase
{
    int OnRun() override
    {
        FPeers Peers;
        return Peers.Run() ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FTest)
