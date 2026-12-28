// Copyright (c) 2026 Maho Engine contributors.
#include "GameplayScriptsInternal.h"

#include <ReplicationComponent/ReplicationComponent.h>
#include <ScriptFeature/GameplayFields.h>

#include <charconv>

namespace Maho
{
using GameplayScriptDetail::Get;
using GameplayScriptDetail::List;
using GameplayScriptDetail::Name;
using GameplayScriptDetail::ParseFields;
using GameplayScriptDetail::Require;

namespace
{
std::uint32_t Unsigned(const FScriptValue& X)
{
    Require(X.IsInt() && std::in_range<std::uint32_t>(X.AsInt()), "expected a uint32");
    return static_cast<std::uint32_t>(X.AsInt());
}

double Number(const FScriptValue& X)
{
    Require(X.IsNumber(), "expected a number");
    return X.AsDouble();
}

FScriptValue Counter(std::uint64_t X)
{
    return X <= INT64_MAX ? FScriptValue::MakeInt(static_cast<std::int64_t>(X)) : GameplayFields::ToScalar(X);
}

Gameplay::FReplicationField ProjectionField(const FScriptValue& Field)
{
    if (Field.IsString()) { return {Name(Field)}; }
    Gameplay::FReplicationField Result{Name(Get(Field,"Name"))};
    if (auto* Reference = Field.FindMapValue("Reference"))
    {
        using E = Gameplay::EReplicationReference;
        if (Reference->AsString() == "Entity") { Result.Reference = E::Entity; }
        else if (Reference->AsString() == "Parent") { Result.Reference = E::Parent; }
        else { throw std::runtime_error("invalid replication reference"); }
    }
    if (Field.FindMapValue("Min") || Field.FindMapValue("Max") || Field.FindMapValue("Bits"))
    {
        Result.Quantization = Gameplay::FReplicationQuantization{
            Number(Get(Field,"Min")),Number(Get(Field,"Max")),Unsigned(Get(Field,"Bits"))};
    }
    return Result;
}

Gameplay::EReplicationAudience Audience(const FScriptValue& Value)
{
    using E = Gameplay::EReplicationAudience;
    const auto Key = Value.AsString();
    if (Key == "Relevant") { return E::Relevant; }
    if (Key == "Owner") { return E::Owner; }
    if (Key == "NonOwnerRelevant") { return E::NonOwnerRelevant; }
    throw std::runtime_error("invalid replication audience");
}
} // namespace

bool FGameplayScripts::BindReplication(Gameplay::FReplicationModel& Model)
{
    if (Impl->Sealed || Impl->Closed || Impl->Replication || Model.Schema().IsSealed()) { return false; }
    using T = Gameplay::FReplicationComponent;
    using namespace GameplayFields;
    auto Listeners = std::make_shared<FImpl::FListeners>();
    if (!Bind(FGameplaySchema::Native<T>("Replication",{
        Published<T>("Object",&T::Object), Published<T>("Generation",&T::Generation),
        Input<T>("Controller",&T::Controller), Published<T>("AuthorityEpoch",&T::AuthorityEpoch)
    },true))) { return false; }
    Impl->Replication = &Model;
    Impl->Listeners = std::move(Listeners);
    return true;
}

void FGameplayScripts::FImpl::DeclareReplication(const V& Data)
{
    const auto& Declarations = List(Get(Data,"Replications"));
    const auto& Commands = List(Get(Data,"NetworkCommands"));
    if (!Replication)
    {
        Require(Declarations.empty() && Commands.empty(),"missing replication model");
        return;
    }
    auto& Contract = Replication->Schema();
    // A second view of the same native row could rename a published value
    // into a writable field and bypass the operation's declared write set.
    // Components that only native code uses need no script binding.
    if (Replication->Role() == Gameplay::EReplicationRole::Subscriber)
    {
        for (const auto& Domain : Contract.Domains())
        {
            for (const auto& [Label,Type] : Types)
            {
                if (Domain.Component->Descriptor().TypeId == Type->Descriptor().TypeId)
                {
                    Require(Domain.Component == Type.get(),"conflicting replicated component view " + Label);
                }
            }
        }
    }
    for (const auto& D : Declarations)
    {
        const auto Key = Name(Get(D,"Component"));
        auto Type = Types.find(Key);
        Require(Type != Types.end() && Key != "Replication","invalid replication component " + Key);
        const auto& Domains = List(Get(D,"Domains"));
        Require(!Domains.empty(),"missing replication domains");
        for (const auto& Entry : Domains)
        {
            Gameplay::FReplicationDomain Domain;
            Domain.Component = Type->second.get();
            Domain.Id = Unsigned(Get(Entry,"Id"));
            Domain.Name = Name(Get(Entry,"Name"));
            Require(Get(Entry,"Authority").AsString() == "Server","invalid replication authority");
            Domain.Audience = Audience(Get(Entry,"Audience"));
            if (auto* Priority = Entry.FindMapValue("Priority")) { Domain.Priority = Unsigned(*Priority); }
            if (auto* Frequency = Entry.FindMapValue("Frequency")) { Domain.Frequency = Number(*Frequency); }
            for (const auto& Field : List(Get(Entry,"Fields"))) { Domain.Fields.push_back(ProjectionField(Field)); }
            if (!Contract.AddDomain(std::move(Domain))) { throw std::runtime_error(std::string(Contract.Error())); }
        }
    }
    for (const auto& D : Commands)
    {
        using Dir = Gameplay::EReplicationDirection;
        const auto Text = Name(Get(D,"Direction"));
        Dir Route;
        if (Text == "OwnerToAuthority") Route = Dir::OwnerToAuthority;
        else if (Text == "AuthorityToOwner") Route = Dir::AuthorityToOwner;
        else if (Text == "AuthorityToRelevant") Route = Dir::AuthorityToRelevant;
        else if (Text == "AuthorityToObserver") Route = Dir::AuthorityToObserver;
        else throw std::runtime_error("invalid network message direction");
        if (!Contract.AddCommand({Unsigned(Get(D,"Id")), Name(Get(D,"Name")),
            Unsigned(Get(D,"Version")), ParseFields(D), Route}))
        {
            throw std::runtime_error(std::string(Contract.Error()));
        }
    }
    for (auto& C : Contract.Commands())
    {
        Require(!Operations.contains(C.Name),"ambiguous gameplay command " + C.Name);
    }
}

bool FGameplayScripts::FImpl::NetworkCommand(std::string_view Key, bool Event) const
{
    if (!Replication) { return false; }
    for (auto& C : Replication->Schema().Commands())
        if (C.Name == Key) return Event == (C.Direction != Gameplay::EReplicationDirection::OwnerToAuthority);
    return false;
}

bool FGameplayScripts::FImpl::Projected(const FGameplaySchema& Type) const
{
    if (!Replication) { return false; }
    for (auto& D : Replication->Schema().Domains())
    {
        if (D.Component->Descriptor().TypeId == Type.Descriptor().TypeId) { return true; }
    }
    return false;
}

void FGameplayScripts::FImpl::SelectExecution(FFeature& F, const V& D)
{
    const auto& Execution = Get(D,"Execution");
    if (Execution.IsNull()) { return; }
    Require(Replication && !F.Replay,"network execution requires a live replication model");
    const auto Side = Name(Execution);
    Require(Side == "Authority" || Side == "Client","invalid gameplay execution role");
    // A headless authority does not need to bind the client's native UI.
    F.Enabled = (Replication->Role() == Gameplay::EReplicationRole::Publisher) == (Side == "Authority");
}

void FGameplayScripts::FImpl::BindEvents(FFeature& F, const V& D)
{
    const auto& Events = List(Get(D,"Events"));
    const auto& Emits = List(Get(D,"Emits"));
    Require(F.Phases.contains("OnEvent") == !Events.empty(),"OnEvent requires Events");
    const auto& Handles = List(Get(D,"Handles"));
    const auto& Watches = List(Get(D,"Observe"));
    Require(F.Phases.contains("OnCommand") == !Handles.empty(),"OnCommand requires Handles");
    Require(F.Phases.contains("OnChanged") == !Watches.empty(),"OnChanged requires Observe");
    const bool Decisions = F.Phases.contains("OnDecision");
    const bool UsesNetwork = !Events.empty() || !Emits.empty() || D.FindMapValue("Handles") || D.FindMapValue("Observe") ||
        Decisions || !F.Submissions.empty();
    Require(!UsesNetwork || (Replication && !F.Replay), "network gameplay requires a live replication model");
    if (!Replication) { return; }
    const bool Authority = Replication->Role() == Gameplay::EReplicationRole::Publisher;
    const auto Side = Get(D,"Execution").AsString();
    if (Side == "Client") { Require(Handles.empty() && Emits.empty(),"clients cannot handle network commands or emit events"); }
    if (Side == "Authority")
    {
        Require(Watches.empty() && Events.empty() && !Decisions && F.Submissions.empty(),
            "authority cannot consume subscriber events or submit network commands");
    }
    // Ownership checks read this column even when the feature does not
    // explicitly expose the native identity row to Lua.
    const auto* Identity = Types.at("Replication")->Descriptor().TypeId;
    if (std::find(F.Columns.begin(),F.Columns.end(),Identity) == F.Columns.end()) { F.Columns.push_back(Identity); }

    std::weak_ptr<FListeners> Lifetime = Listeners;
    std::set<std::string> Names;
    for (const auto& Item : Emits)
    {
        auto Key = Name(Item);
        Require(NetworkCommand(Key,true) && F.Emissions.insert(Key).second,"unknown or duplicate emission " + Key);
        // Project visibility filters and reference resolution may inspect other columns.
        if (Authority) F.JoinWorld = true;
    }
    for (const auto& Item : Events)
    {
        auto Key = Name(Item);
        Require(NetworkCommand(Key,true) && Names.insert(Key).second,"unknown or duplicate event " + Key);
        if (Authority) continue;
        Require(Replication->OnEvent(Key,[this,&F,Lifetime](const Gameplay::FReplicationEvent& Message)
        {
            if (Lifetime.expired() || !F.Base.Registry) return false;
            FEvent Event{Message.Entity,V::MakeMap({
                {"Entity",V::MakeInt(static_cast<std::int64_t>(Message.Entity.Pack()))},
                {"Name",V::MakeString(Message.Name)},{"Data",Message.Data},
                {"Sequence",Counter(Message.Sequence)},{"BaselineStep",Counter(Message.BaselineStep)}
            })};
            return Dispatch(F,"OnEvent",nullptr,{},&Event);
        }),"cannot bind network event " + Key);
    }
    for (const auto& Item : Handles)
    {
        auto Key = Name(Item);
        Require(NetworkCommand(Key) && Names.insert(Key).second,"unknown or duplicate handled command " + Key);
        if (!Authority) { continue; }
        Require(Replication->Handle(Key,[this,&F,Lifetime](const Gameplay::FReplicationInvocation& Cmd)
        {
            using E = Gameplay::EReplicationDecision;
            if (Lifetime.expired() || !F.Base.Registry) { return E::Reject; }
            FEvent Event{Cmd.Entity,V::MakeMap({
                {"Entity",V::MakeInt(static_cast<std::int64_t>(Cmd.Entity.Pack()))},
                {"Sender",Counter(Cmd.Sender)}, {"Sequence",Counter(Cmd.Sequence)}, {"Step",Counter(Cmd.Step)},
                {"Name",V::MakeString(Cmd.Name)}, {"Data",Cmd.Data}
            }),&Cmd};
            return Dispatch(F,"OnCommand",nullptr,{},&Event) ? Event.Decision : E::Reject;
        }),"cannot bind network command " + Key);
    }
    for (const auto& Watch : Watches)
    {
        Require(Get(Watch,"Source").AsString() == "Replication","invalid observation source");
        auto Key = Name(Get(Watch,"Component"));
        const auto& Type = F.Resolve(Key,false);
        std::vector<std::string> Fields;
        for (const auto& Field : List(Get(Watch,"Fields")))
        {
            auto Label = Name(Field);
            bool Found = false;
            for (auto& Domain : Replication->Schema().Domains())
            {
                if (Domain.Component->Descriptor().TypeId != Type.Descriptor().TypeId) { continue; }
                for (auto& X : Domain.Fields) { if (X.Name == Label) { Found = true; break; } }
            }
            Require(Found && std::find(Fields.begin(),Fields.end(),Label) == Fields.end(),
                "invalid observed field " + Label);
            Fields.push_back(std::move(Label));
        }
        Require(!Fields.empty(),"empty observation");
        if (Authority) { continue; }
        Require(Replication->Observe(Key,std::move(Fields),[this,&F,Lifetime](const Gameplay::FReplicationChange& Change)
        {
            if (Lifetime.expired() || !F.Base.Registry) { return false; }
            FEvent Event{Change.Entity,V::MakeMap({
                {"Component",V::MakeString(Change.Component)}, {"Source",V::MakeString("Replication")},
                {"Old",Change.Old}, {"New",Change.New}, {"Initial",V::MakeBool(Change.Initial)}
            })};
            return Dispatch(F,"OnChanged",nullptr,{},&Event);
        }),"cannot bind observation for " + Key);
    }
    if (!Authority && Decisions) { Listeners->Decisions.push_back(&F); }
}

void FGameplayScripts::FImpl::BindDecisions()
{
    if (!Listeners || Listeners->Decisions.empty()) { return; }
    std::weak_ptr<FListeners> Lifetime = Listeners;
    Require(Replication->OnDecision([this,Lifetime](std::uint64_t Sequence,bool Accepted)
    {
        auto Bound = Lifetime.lock();
        if (!Bound) { return false; }
        for (auto* Feature : Bound->Decisions)
        {
            FEvent Event{{},V::MakeMap({{"Sequence",Counter(Sequence)},{"Accepted",V::MakeBool(Accepted)}})};
            if (!Dispatch(*Feature,"OnDecision",nullptr,{},&Event)) { return false; }
        }
        return true;
    }),"cannot bind network command decisions");
}

FScriptValue FGameplayScripts::FImpl::FCall::IsOwner(const FScriptArray& Args)
{
    Require(Owner.Replication && Args.size() == 1 && !Feature.Replay, "invalid ownership query");
    return V::MakeBool(Owner.Replication->IsOwner(Entity(Args[0])));
}

FScriptValue FGameplayScripts::FImpl::FCall::Resolve(const FScriptArray& Args)
{
    Require(Owner.Replication && Args.size() == 1 && !Feature.Replay, "invalid object lookup");
    std::uint64_t Object = 0;
    if (Args[0].IsInt() && Args[0].AsInt() > 0) { Object = static_cast<std::uint64_t>(Args[0].AsInt()); }
    else
    {
        auto Text = Args[0].AsString();
        Require(Text.size() == 16,"invalid replication object");
        auto End = Text.data()+Text.size();
        auto Parsed = std::from_chars(Text.data(),End,Object,16);
        Require(Parsed.ec == std::errc{} && Parsed.ptr == End,"invalid replication object");
    }
    auto E = Owner.Replication->Resolve(Object);
    if (!E.IsValid() || !Registry.IsAlive(E) || !Registry.IsPartitionGroupActive(Registry.GetEntityPartitionGroup(E)))
    {
        return {};
    }
    Charge(1,0);
    Observed.insert(E.Pack());
    return V::MakeInt(static_cast<std::int64_t>(E.Pack()));
}
} // namespace Maho
