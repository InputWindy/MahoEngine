// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplaySchema/GameplayFields.h>
#include <ReplicationFeature/ReplicationFeature.h>

#include <algorithm>
#include <cstdio>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using FGame = TGameplayFramework<ESpaceDimType::Space2D>;
using R = EReplicationResult;
using Role = EReplicationRole;
using FBytes = std::vector<std::byte>;
using FRecords = std::vector<FReplicationRecord>;

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "Replication adversarial line %d: %s\n", \
    __LINE__, #__VA_ARGS__); return false; } } while (false)

struct FShip
{
    std::int32_t Hull = 0;
    std::int32_t Cargo = -1;
    std::int32_t Signal = -1;
    std::int32_t Local = 0;
    bool Active = true;
};

auto ShipSchema()
{
    using GameplayFields::Input;
    return FGameplaySchema::Native<FShip>("Ship", {
        Input<FShip>("Hull", &FShip::Hull), Input<FShip>("Cargo", &FShip::Cargo),
        Input<FShip>("Signal", &FShip::Signal), Input<FShip>("Local", &FShip::Local),
        Input<FShip>("Active", &FShip::Active)}, true);
}

bool IdentityRecovery()
{
    auto Type = ShipSchema();
    FReplicationModel Model(Role::Publisher);
    FGame World;
    CHECK(Type && Model.Schema().AddDomain({1, "Public", Type.get(), {{"Hull"}}}) && Model.Schema().Seal());
    const FReplicationScope S{9, 1, 8, Model.Schema().Version()};
    auto* Src = World.AddFeature<FReplicationFeature>(S.World, Model);
    CHECK(Src && World.Initialize() && Src->Open({S, Role::Publisher}));
    auto& Registry = World.GetRegistry();
    // Same archetype, in scan order. The failed attempt encounters an automatic
    // ID and a new incarnation of 7 before finding the original 7 still alive.
    const auto Auto = Registry.CreateEntity(FReplicationComponent{9, 1, 0, 1}, FShip{1});
    const auto Candidate = Registry.CreateEntity(FReplicationComponent{8, 1, 0, 1}, FShip{2});
    const auto Original = Registry.CreateEntity(FReplicationComponent{7, 1, 0, 1}, FShip{3});
    CHECK(Auto.IsValid() && Candidate.IsValid() && Original.IsValid());
    CHECK(Src->Publish(World, S, 4096) == R::Success);
    const auto Wire = Src->State(S)->Packet();
    const FBytes Before(Wire.begin(), Wire.end());
    *Registry.GetComponent<FReplicationComponent>(Auto) = {};
    *Registry.GetComponent<FReplicationComponent>(Candidate) = {7, 2, 0, 1};
    CHECK(Src->Publish(World, S, 4096) == R::Invalid);
    const auto* Untouched = Registry.GetComponentConst<FReplicationComponent>(Auto);
    CHECK(!Untouched->Object && !Untouched->Generation && !Untouched->AuthorityEpoch);
    CHECK(Model.Resolve(7) == Original && std::ranges::equal(Src->State(S)->Packet(), Before));
    CHECK(Registry.DestroyEntity(Candidate) && Src->Publish(World, S, 4096) == R::Success);
    const auto Assigned = *Registry.GetComponentConst<FReplicationComponent>(Auto);
    CHECK(Assigned.Object && Assigned.Generation && Assigned.AuthorityEpoch && Model.Resolve(Assigned.Object) == Auto);
    CHECK(Model.Resolve(7) == Original && !Model.Resolve(8).IsValid());
    Registry.GetComponent<FReplicationComponent>(Original)->Controller = 8;
    CHECK(Src->Publish(World, S, 4096) == R::Invalid); // new owner, stale grant
    CHECK(Model.Transfer(Original, 8) && Src->Publish(World, S, 4096) == R::Success);
    CHECK(Registry.DestroyEntity(Original) && Src->Publish(World, S, 4096) == R::Success);
    const auto Reused = Registry.CreateEntity(FReplicationComponent{7, 1, 0, 1}, FShip{4});
    CHECK(Reused.IsValid() && Src->Publish(World, S, 4096) == R::Invalid);
    Registry.GetComponent<FReplicationComponent>(Reused)->Generation = 2;
    CHECK(Src->Publish(World, S, 4096) == R::Success && Model.Resolve(7) == Reused);
    return true;
}

bool CommandBoundary()
{
    auto Type = ShipSchema();
    bool Visible = true;
    unsigned Calls = 0;
    FReplicationModel Model(Role::Publisher);
    FGame World;
    auto& Schema = Model.Schema();
    CHECK(Type && Schema.AddDomain({1, "Public", Type.get(), {{"Hull"}}}));
    CHECK(Schema.AddCommand({8, "Repair", 1, {{"Mode", EGameplayScalar::Int32, {}, true, {1, 2}}}}));
    CHECK(Schema.Seal() && Model.SetRelevance([&](const auto&, auto, auto) { return Visible; }));
    CHECK(Model.Handle("Repair", [&](const FReplicationInvocation& Cmd)
    {
        ++Calls;
        if (!Cmd.Set(Cmd.Entity, *Type, "Hull", FGameplayValue::MakeInt(33)))
            return EReplicationDecision::Reject;
        // Even a careless handler returning Accept cannot commit half an edit.
        if (Cmd.Data.FindMapValue("Mode")->AsInt() == 1)
            (void)Cmd.Set(Cmd.Entity, *Type, "Active", FGameplayValue::MakeInt(1));
        return EReplicationDecision::Accept;
    }));
    const FReplicationScope Scope{9, 1, 8, Schema.Version()};
    auto* Src = World.AddFeature<FReplicationFeature>(Scope.World, Model);
    CHECK(Src && World.Initialize() && Src->Open({Scope, Role::Publisher}));
    auto& Registry = World.GetRegistry();
    const auto E = Registry.CreateEntity(FReplicationComponent{7, 1, Scope.Observer, 1}, FShip{13});
    CHECK(E.IsValid() && Src->Publish(World, Scope, 4096) == R::Success);
    FCommandOutbox Out(Scope);
    auto Decide = [&](const FBytes& Bytes, std::uint64_t Grant, bool Accepted)
    {
        const auto Next = Out.Confirmed() + 1;
        CHECK(Out.Submit(1, {7, 1, 8}, Grant, Bytes) == ECommandResult::Success);
        CHECK(Src->ReceiveCommand(Scope, Out.Packet()) == ECommandResult::Success);
        CHECK(Src->DecideNext(World, Scope) && !Src->DecideNext(World, Scope));
        FCommandDecisions Decisions;
        CHECK(Out.Confirm(Src->Received(Scope)->Receipt(), Decisions) == ECommandResult::Success);
        CHECK(Decisions.First == Next && Decisions.Last == Next && Decisions.Accepted(Next) == Accepted);
        return true;
    };
    FBytes Good, InvalidSet;
    CHECK(Schema.EncodeCommand(8, FGameplayValue::MakeMap({{"Mode", FGameplayValue::MakeInt(2)}}), Good));
    CHECK(Schema.EncodeCommand(8, FGameplayValue::MakeMap({{"Mode", FGameplayValue::MakeInt(1)}}), InvalidSet));
    auto Bad = Good;
    Bad.back() = std::byte{3}; // outside the declared enum
    CHECK(Decide(Bad, 1, false));
    Bad = Good;
    Bad.front() ^= std::byte{1}; // incompatible command schema
    CHECK(Decide(Bad, 1, false));
    Bad.pop_back();
    CHECK(Decide(Bad, 1, false));
    Visible = false;
    CHECK(Decide(Good, 1, false));
    Visible = true;
    CHECK(Model.Transfer(E, 77) && Model.Transfer(E, Scope.Observer));
    CHECK(Decide(Good, 1, false) && Calls == 0);
    CHECK(Decide(InvalidSet, 3, false) && Calls == 1 && Registry.GetComponentConst<FShip>(E)->Hull == 13);
    CHECK(Decide(Good, 3, true) && Calls == 2 && Registry.GetComponentConst<FShip>(E)->Hull == 33);
    return true;
}

// A raw publisher can send a well-formed state packet with an invalid
// gameplay projection. The subscriber must validate it before committing.
struct FPair
{
    explicit FPair(std::size_t Limit = 64) : Replica(Role::Subscriber, Scope.Observer, Limit) {}
    FReplicationScope Scope{17, 1, 23};
    std::unique_ptr<FGameplaySchema> Type = ShipSchema();
    FReplicationModel Replica;
    FReplicationFeature External{Scope.World, Replica};
    FGame A, B;
    FReplicationFeature* Src = A.AddFeature<FReplicationFeature>(Scope.World);
    FReplicationFeature* Dst = B.AttachExternalFeature(&External) ? &External : nullptr;

    bool Configure()
    {
        using Audience = EReplicationAudience;
        auto& Schema = Replica.Schema();
        CHECK(Type && Src && Dst);
        CHECK(Schema.AddDomain({1, "Public", Type.get(), {{"Hull"}, {"Active"}}}));
        CHECK(Schema.AddDomain({2, "Owner", Type.get(), {{"Cargo"}}, Audience::Owner}));
        CHECK(Schema.AddDomain({3, "Other", Type.get(), {{"Signal"}}, Audience::NonOwnerRelevant}));
        CHECK(Schema.Seal());
        Scope.Schema = Schema.Version();
        return true;
    }

    bool Open()
    {
        return A.Initialize() && B.Initialize() && Src->Open({Scope, Role::Publisher}) &&
            Dst->Open({Scope, Role::Subscriber});
    }

    FReplicationRecord Field(std::uint32_t Domain, int Value, std::uint64_t Object = 1) const
    {
        FReplicationRecord Row{{Object, 1, Domain}, {}};
        const FShip Ship{Value, Value, Value};
        if (!Replica.Schema().Encode(Domain, &Ship, Row.Payload)) return {};
        return Row;
    }

    FReplicationRecord Grant(unsigned Epoch = 1) const
    {
        FReplicationRecord Row{{1, 1, UINT32_MAX}, FBytes(8)};
        Row.Payload.back() = static_cast<std::byte>(Epoch);
        return Row;
    }

    bool Build(const FRecords& Records, std::size_t Budget = 4096)
    {
        const auto Project = [&](const IECSRegistry&, FReplicationScope) -> const FRecords& { return Records; };
        return Src->Publish(A, Scope, Budget, Project, true) == R::Success;
    }

    R Apply() { return Dst->Apply(B, Scope, Src->State(Scope)->Packet()); }
    bool Send(const FRecords& Records) { return Build(Records) && Apply() == R::Success; }
    FBytes Ack() const
    {
        const auto Data = Dst->State(Scope)->Ack();
        return {Data.begin(), Data.end()};
    }
    const FShip* Read() const { return B.GetRegistry().GetComponentConst<FShip>(Replica.Resolve(1)); }
};

bool CloseBarrier(FTaskSystem& Tasks)
{
    FPair P;
    CHECK(P.Configure() && P.Open() && P.Send({P.Field(1, 73), P.Field(2, 42), P.Grant()}));
    const auto E = P.Replica.Resolve(1);
    CHECK(E.IsValid() && P.Replica.IsOwner(E));
    CHECK(!P.B.DetachExternalFeature(P.Dst) && P.B.IsAttached(*P.Dst, &P.B.GetRegistry()));
    CHECK(!P.Dst->Close(P.Scope) && !P.Dst->Close(P.A, P.Scope));
    bool Guarded = false;
    CHECK(P.B.WithCompletedTick([&](IECSRegistry&, const FGameplayTickProgress&)
        { Guarded = !P.Dst->Close(P.B, P.Scope); }) && Guarded);
    Tasks.Advance(1);
    FGameplayFrameParams Params;
    Params.Tasks = &Tasks;
    Params.bWaitTasksAtFrameEnd = false;
    CHECK(P.B.Tick(Params) == EGameplayTickResult::Pending);
    CHECK(!P.Dst->Close(P.B, P.Scope) && P.Dst->State(P.Scope));
    CHECK(P.B.FinishTick() == EGameplayTickResult::Success && P.Read() && P.Read()->Cargo == 42);
    CHECK(P.Dst->Close(P.B, P.Scope) && !P.Dst->State(P.Scope) && !P.B.GetRegistry().IsAlive(E));
    CHECK(!P.Replica.Resolve(1).IsValid() && !P.Replica.Stats().PendingChanges);
    CHECK(P.B.DetachExternalFeature(P.Dst) && !P.B.IsAttached(*P.Dst, &P.B.GetRegistry()));
    return true;
}

bool Completion(bool ControlOnly, bool AnotherObject)
{
    FPair P;
    int Calls = 0;
    CHECK(P.Configure() && P.Replica.Observe("Ship", {"Cargo"}, [&](const auto& Change)
    {
        ++Calls;
        return Change.Initial;
    }) && P.Open());
    auto First = ControlOnly ? P.Grant() : P.Field(2, 9);
    First.Priority = 10;
    const auto Extra = P.Field(1, 45, 2);
    const auto Budget = KReplicationHeaderBytes + KReplicationOperationBytes + First.Payload.size();
    CHECK(P.Build({First, Extra}, Budget) && !P.Src->State(P.Scope)->Staged().Complete);
    CHECK(P.Apply() == R::Success && P.Dst->State(P.Scope)->Current().Records.size() == 1);
    CHECK(!P.Read() && !P.Replica.Resolve(1).IsValid() && !P.Replica.Stats().PendingChanges);
    CHECK(P.Dst->Dispatch(P.B) && !Calls);
    const auto Before = P.Ack();
    FRecords Complete{First};
    if (AnotherObject) Complete.push_back(Extra);
    CHECK(P.Build(Complete) && P.Src->State(P.Scope)->Staged().Complete);
    // No bytes changed on the first object, yet the complete image cannot
    // keep an orphan grant or private data without its grant.
    CHECK(P.Apply() == R::Invalid && P.Ack() == Before && !P.Replica.Resolve(2).IsValid());
    CHECK(!P.Dst->State(P.Scope)->Staged().Sequence);
    CHECK(P.Send({P.Grant(), P.Field(2, 9)}) && P.Read() && P.Read()->Cargo == 9);
    CHECK(P.Dst->Dispatch(P.B) && Calls == 1);
    return true;
}

bool PartialGrant()
{
    FPair P;
    int Calls = 0;
    CHECK(P.Configure() && P.Replica.Observe("Ship", {"Cargo"}, [&](const auto& Change)
    {
        ++Calls;
        return Change.Initial && Change.New.FindMapValue("Cargo")->AsInt() == 8;
    }) && P.Open());
    CHECK(P.Send({P.Field(1, 10), P.Field(2, 7), P.Grant()}));
    const auto E = P.Replica.Resolve(1);
    CHECK(P.Replica.IsOwner(E) && P.Replica.Stats().PendingChanges == 1);
    auto Public = P.Field(1, 11), Private = P.Field(2, 8);
    Public.Priority = Private.Priority = 10;
    const auto Budget = KReplicationHeaderBytes + 2*KReplicationOperationBytes +
        Public.Payload.size() + Private.Payload.size();
    CHECK(P.Build({Public, Private, P.Grant(2)}, Budget) && P.Apply() == R::Success);
    CHECK(!P.Dst->State(P.Scope)->Current().Complete && P.Dst->State(P.Scope)->Current().Records.size() == 2);
    CHECK(P.Replica.Resolve(1) == E && !P.Replica.IsOwner(E) && P.Read()->Hull == 11 && P.Read()->Cargo == -1);
    CHECK(!P.Replica.Stats().PendingChanges && P.Dst->Dispatch(P.B) && !Calls);
    Public = P.Field(1, 12);
    Public.Priority = 10;
    CHECK(P.Build({Public, Private, P.Grant(2)}, Budget) && P.Apply() == R::Success);
    CHECK(P.Read()->Hull == 12 && P.Read()->Cargo == -1 && !P.Replica.Stats().PendingChanges);
    CHECK(P.Send({Public, Private, P.Grant(2)}) && P.Replica.Resolve(1) == E && P.Replica.IsOwner(E));
    CHECK(P.Read()->Cargo == 8 && P.Dst->Dispatch(P.B) && Calls == 1);
    return true;
}

bool ReplicaGenerations()
{
    FPair P;
    CHECK(P.Configure() && P.Open());
    auto New = P.Field(1, 5);
    New.Key.Generation = 2;
    CHECK(P.Send({New}) && P.Read()->Hull == 5);
    CHECK(P.Send({}) && !P.Read());
    const auto Before = P.Ack();
    CHECK(P.Build({P.Field(1, 7)}) && P.Apply() == R::Invalid && P.Ack() == Before);
    CHECK(P.Send({New}) && P.Read()->Hull == 5);
    New.Key.Object = std::uint64_t{1} << 63;
    CHECK(P.Build({New}) && P.Apply() == R::Invalid && P.Read()->Hull == 5);
    New.Key.Generation = 1;
    CHECK(P.Send({New}) && P.Replica.Resolve(New.Key.Object).IsValid());
    return true;
}

bool RejectedImages()
{
    int Calls = 0;
    FPair P;
    CHECK(P.Configure() && P.Replica.Observe("Ship", {"Hull"}, [&](const auto&) { ++Calls; return true; }));
    CHECK(P.Open() && P.Send({P.Field(1, 13)}) && P.Dst->Dispatch(P.B) && Calls == 1);
    const auto E = P.Replica.Resolve(1);
    const auto Before = P.Ack();
    const auto Cursor = P.B.GetRegistry().GetWriteVersion();
    auto BadBool = P.Field(1, 2, 2);
    BadBool.Payload.back() = std::byte{2};
    auto Truncated = P.Field(1, 3, 2);
    Truncated.Payload.pop_back();
    auto WrongField = P.Field(2, 4, 2);
    WrongField.Key.Domain = 3;
    auto Unknown = P.Field(1, 5, 2);
    Unknown.Key.Domain = 54;
    auto BadGrant = P.Grant();
    BadGrant.Payload.pop_back();
    const auto Changed = P.Field(1, 99);
    for (const FRecords& Bad : std::vector<FRecords>{{Changed, BadBool}, {Changed, Truncated},
        {Changed, Unknown}, {Changed, WrongField}, {Changed, P.Grant(0)}, {Changed, BadGrant},
        {Changed, P.Grant(), P.Field(3, 1)}, {Changed, P.Field(2, 4), P.Field(3, 5)}})
    {
        CHECK(P.Build(Bad) && P.Apply() == R::Invalid);
        CHECK(P.Ack() == Before && !P.Dst->State(P.Scope)->Staged().Sequence);
        CHECK(P.Replica.Resolve(1) == E && !P.Replica.Resolve(2).IsValid() && P.Read()->Hull == 13);
        CHECK(P.B.GetRegistry().GetWriteVersion() == Cursor && !P.Replica.Stats().PendingChanges);
        CHECK(P.Dst->Dispatch(P.B) && Calls == 1);
    }
    CHECK(P.Send({Changed}) && P.Apply() == R::Duplicate && P.Dst->Dispatch(P.B) && Calls == 2);
    return true;
}

bool Notifications()
{
    std::vector<std::int64_t> Values;
    FPair P;
    CHECK(P.Configure() && P.Replica.Observe("Ship", {"Cargo"}, [&](const FReplicationChange& Change)
    {
        if (const auto* Value = Change.New.FindMapValue("Cargo")) Values.push_back(Value->AsInt());
        return true;
    }));
    CHECK(P.Open() && P.Send({P.Field(1, 10), P.Field(3, 25)}));
    CHECK(!P.Replica.Stats().PendingChanges && P.Dst->Dispatch(P.B) && Values.empty());
    const auto E = P.Replica.Resolve(1);
    CHECK(P.Replica.Write(E, *P.Type, 3, FGameplayValue::MakeInt(91)));
    CHECK(!P.Replica.Write(E, *P.Type, 1, FGameplayValue::MakeInt(99)));
    CHECK(P.Send({P.Field(1, 10), P.Field(2, 7), P.Grant()}) && P.Replica.IsOwner(E));
    CHECK(P.Read()->Cargo == 7 && P.Read()->Signal == -1 && Values.empty());
    CHECK(P.Send({P.Field(1, 11), P.Field(3, 26)}) && !P.Replica.IsOwner(E));
    CHECK(P.Read()->Cargo == -1 && P.Read()->Signal == 26 && P.Read()->Local == 91);
    CHECK(P.Dst->Dispatch(P.B) && std::ranges::find(Values, 7) == Values.end());
    Values.clear();
    CHECK(P.Send({P.Field(1, 12), P.Field(2, 8), P.Grant(3)}));
    CHECK(P.Dst->Dispatch(P.B) && P.Dst->Dispatch(P.B) && Values == std::vector<std::int64_t>{8});
    return true;
}

bool QueueRecovery()
{
    int Calls = 0;
    FPair P(1);
    CHECK(P.Configure() && P.Replica.Observe("Ship", {"Hull"}, [&](const auto&) { ++Calls; return true; }));
    CHECK(P.Open() && P.Send({P.Field(1, 10)}) && P.Replica.Stats().PendingChanges == 1);
    const auto Before = P.Ack();
    CHECK(P.Build({P.Field(1, 20)}) && P.Apply() != R::Success);
    CHECK(P.Ack() == Before && P.Read()->Hull == 10 && P.Dst->Dispatch(P.B) && Calls == 1);
    CHECK(P.Apply() == R::Success && P.Read()->Hull == 20 && P.Dst->Dispatch(P.B) && Calls == 2);
    return true;
}

bool MixedNotice()
{
    std::vector<std::int64_t> Hulls;
    FPair P;
    CHECK(P.Configure() && P.Replica.Observe("Ship", {"Cargo", "Hull"}, [&](const FReplicationChange& Change)
    {
        if (Change.New.FindMapValue("Cargo") || Change.Old.FindMapValue("Cargo")) return false;
        const auto* Hull = Change.New.FindMapValue("Hull");
        if (!Hull) return false;
        Hulls.push_back(Hull->AsInt());
        return true;
    }));
    CHECK(P.Open() && P.Send({P.Field(1, 10), P.Field(2, 9), P.Grant()}));
    CHECK(P.Send({P.Field(1, 10), P.Field(2, 8), P.Grant()})); // only private field changed
    CHECK(P.Send({P.Field(1, 11), P.Field(3, 4)})); // revoke before dispatch
    CHECK(P.Dst->Dispatch(P.B) && Hulls == std::vector<std::int64_t>{10, 11});
    return true;
}

class FTest final : public FEngineBase
{
    int OnRun() override
    {
        bool Passed = IdentityRecovery();
        Passed &= CommandBoundary();
        Passed &= CloseBarrier(TaskSystem());
        for (bool Control : {false, true})
            for (bool Other : {false, true}) Passed &= Completion(Control, Other);
        Passed &= RejectedImages();
        Passed &= PartialGrant();
        Passed &= ReplicaGenerations();
        Passed &= Notifications();
        Passed &= MixedNotice();
        Passed &= QueueRecovery();
        return Passed ? 0 : 1;
    }
};
} // namespace
MAHO_IMPLEMENT_ENGINE(FTest)
