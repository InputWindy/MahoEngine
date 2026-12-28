// Copyright (c) 2026 Maho Engine contributors.
#include "ReplicationModelInternal.h"
#include <cstring>

namespace Maho::Gameplay
{
using namespace Replica;

FReplicationModel::FReplicationModel(EReplicationRole Side, FId Local, std::size_t MaxPending)
    : Impl(std::make_unique<FImpl>(Side, Local, MaxPending)) {}
FReplicationModel::~FReplicationModel() = default;
FReplicationSchema& FReplicationModel::Schema() noexcept { return Impl->Schema; }
const FReplicationSchema& FReplicationModel::Schema() const noexcept { return Impl->Schema; }
EReplicationRole FReplicationModel::Role() const noexcept { return Impl->Side; }
FId FReplicationModel::LocalObserver() const noexcept { return Impl->Local; }
bool FReplicationModel::IsAttached(const IECSRegistry& R) const noexcept { return Impl->Registry == &R; }
const FCommandOutbox* FReplicationModel::Commands(FReplicationScope Scope) const noexcept
{
    const auto* Out = Impl->Outbox;
    return Out && Out->Session == Scope ? Out : nullptr;
}
const FReplicationModelStats& FReplicationModel::Stats() const noexcept { return Impl->Counters; }

bool FReplicationModel::SetRelevance(FRelevance Filter)
{
    if (Impl->Bound || Role() != EReplicationRole::Publisher || !Filter) return false;
    Impl->Relevant = std::move(Filter);
    return true;
}

bool FReplicationModel::Handle(std::string_view Name, FHandler Handler)
{
    if (Impl->Bound || Role() != EReplicationRole::Publisher || !Handler) return false;
    for (const auto& C : Schema().Commands())
        if (C.Name == Name && C.Direction == EReplicationDirection::OwnerToAuthority) return Impl->Handlers.emplace(C.Id, std::move(Handler)).second;
    return false;
}

bool FReplicationModel::Observe(std::string_view Component, std::vector<std::string> Fields, FObserver Callback)
{
    if (Impl->Bound || Role() != EReplicationRole::Subscriber || !Callback || Fields.empty()) return false;
    FWatch Watch{nullptr, {}, std::move(Callback)};
    for (auto& Field : Fields)
    {
        bool Found = false;
        for (auto& D : Schema().Domains())
        {
            if (D.Component->Name() != Component) continue;
            Watch.Type = D.Component;
            for (auto Index : Schema().Indices(D.Id))
            {
                if (Watch.Type->Fields()[Index].Name != Field) continue;
                if (!Found && std::ranges::find(Watch.Fields, Index, &FWatch::FField::Index) != Watch.Fields.end()) return false;
                Watch.Fields.push_back({Index, D.Id});
                Found = true;
                break;
            }
        }
        if (!Found) return false;
    }
    Impl->Watches.push_back(std::move(Watch));
    return true;
}

bool FReplicationModel::OnDecision(FDecision Callback)
{
    if (Impl->Bound || Role() != EReplicationRole::Subscriber || !Callback || Impl->Decisions) return false;
    Impl->Decisions = std::move(Callback);
    return true;
}

bool FReplicationModel::Attach(IECSRegistry& R)
{
    auto& M = *Impl;
    if (M.Bound || !M.MaxPending || !M.Schema.IsSealed() ||
        (Role() != EReplicationRole::Publisher && Role() != EReplicationRole::Subscriber) ||
        (Role() == EReplicationRole::Subscriber && !M.Local)) return false;
    for (auto& D : M.Schema.Domains())
    {
        const auto& Desc = D.Component->Descriptor();
        if (Desc.TypeId == TypeToken<FReplicationComponent>() || !R.RegisterComponentRaw(Desc)) return false;
    }
    M.Registry = &R;
    M.Bound = true;
    return true;
}

void FReplicationModel::Detach() noexcept
{
    auto& M = *Impl;
    M.Registry = nullptr;
    M.Outbox = nullptr;
    M.Handlers.clear();
    M.Watches.clear();
    M.Relevant = {};
    M.SelectGroup = {};
    M.Gather = {};
    M.EventHandlers.clear();
    M.Incoming.reset();
    M.Peers.clear();
    M.GatheredRefs.clear();
    M.Decisions = {};
    M.Replicas.clear();
    M.Pending.clear();
    M.Receipts.clear();
    M.Sources.clear();
    M.Retired.clear();
    M.Rows.clear();
    M.Chunks.clear();
}

bool FReplicationModel::Open(FReplicationScope Scope, EReplicationRole Side, FCommandOutbox* Out,
    IReplicationStream& Stream, FCommandLimits Limits, std::uint32_t MaxEventWaitImages) try
{
    auto& M = *Impl;
    if (Scope.Schema != M.Schema.Version() || Side != Role()) return false;
    if (Side == EReplicationRole::Subscriber)
    {
        if (M.Outbox || !Out || M.Local != Scope.Observer) return false;
        M.Incoming.emplace(Scope, Limits, ECommandLane::Event);
        M.MaxWaitImages = MaxEventWaitImages;
        M.WaitingForTarget = false;
        M.WaitedImages = 0;
        M.Outbox = Out;
    }
    else if (!M.Peers.try_emplace(Scope.Observer, Scope, Stream, Limits).second) return false;
    return true;
}
catch (...) { return false; }

bool FReplicationModel::Close(FReplicationScope Scope)
{
    auto& M = *Impl;
    if (Role() == EReplicationRole::Publisher) return M.Peers.erase(Scope.Observer) != 0;
    if (!M.Outbox || Scope.Observer != M.Local) return false;
    try { if (!M.Install({}, {}, true)) return false; }
    catch (...) { return false; }
    M.Pending.clear();
    M.Counters.PendingChanges = 0;
    M.Receipts.clear();
    M.Outbox = nullptr;
    M.Incoming.reset();
    M.LastStep = 0;
    M.Partial = false;
    return true;
}

FEntity FReplicationModel::Resolve(FId Object) const noexcept
{
    const auto& M = *Impl;
    if (!M.Registry || !Object) return {};
    FEntity E;
    std::uint32_t Generation = 0;
    if (Role() == EReplicationRole::Subscriber)
    {
        const auto It = std::lower_bound(M.Replicas.begin(), M.Replicas.end(), Object,
            [](const auto& Item, auto Key){ return Item.first < Key; });
        if (It == M.Replicas.end() || It->first != Object) return {};
        E = It->second.Entity;
        Generation = It->second.Generation;
    }
    else
    {
        const auto It = M.Sources.find(Object);
        if (It == M.Sources.end()) return {};
        E = It->second.Entity;
        Generation = It->second.Identity.Generation;
    }
    const auto* Identity = M.Registry->GetComponentConst<FReplicationComponent>(E);
    return Identity && Identity->Object == Object && Identity->Generation == Generation &&
        M.Registry->IsPartitionGroupActive(M.Registry->GetEntityPartitionGroup(E)) ? E : FEntity{};
}

bool FReplicationModel::IsReplica(FEntity E) const noexcept
{
    return Role() == EReplicationRole::Subscriber && Impl->Registry &&
        Impl->Registry->HasComponent<FReplicationComponent>(E);
}

bool FReplicationModel::IsOwner(FEntity E) const noexcept
{
    const auto* Identity = Impl->Registry ? Impl->Registry->GetComponentConst<FReplicationComponent>(E) : nullptr;
    return Identity && Impl->Local && Identity->Controller == Impl->Local && Identity->AuthorityEpoch;
}

bool FReplicationModel::CanWrite(FEntity E, const FGameplaySchema& Component, std::size_t Index) const noexcept
{
    if (!Impl->Registry || !Impl->Registry->IsAlive(E) || Index >= Component.Fields().size() ||
        !Component.Fields()[Index].Writable || Component.Descriptor().TypeId == TypeToken<FReplicationComponent>())
        return false;
    if (!IsReplica(E)) return true;
    for (const auto& D : Schema().Domains())
    {
        if (D.Component->Descriptor().TypeId != Component.Descriptor().TypeId) continue;
        if (D.Component != &Component) return false;
        const auto Indices = Schema().Indices(D.Id);
        if (std::ranges::find(Indices, Index) != Indices.end()) return false;
    }
    return true;
}

bool FReplicationModel::Write(FEntity E, const FGameplaySchema& Type, std::size_t Index, const FGameplayValue& Value)
{
    if (!CanWrite(E, Type, Index)) return false;
    auto& R = *Impl->Registry;
    const auto& Desc = Type.Descriptor();
    FComponentTypeDesc Actual;
    if (!R.GetComponentDescriptorRaw(Desc.TypeId, Actual) || Actual.Size != Desc.Size ||
        Actual.Alignment != Desc.Alignment) return false;
    const auto* Source = static_cast<const std::byte*>(R.GetComponentConstRaw(E, Desc.TypeId));
    if (!Source) return false;
    FBytes Bytes(Source, Source + Desc.Size);
    if (!Type.Write(Bytes.data(), Index, Value)) return false;
    if (std::memcmp(Source, Bytes.data(), Desc.Size))
        std::memcpy(R.GetComponentRaw(E, Desc.TypeId), Bytes.data(), Desc.Size);
    return true;
}

bool FReplicationModel::Transfer(FEntity Entity, FId Controller) noexcept
{
    if (Role() != EReplicationRole::Publisher || !Impl->Registry) return false;
    const auto* Current = Impl->Registry->GetComponentConst<FReplicationComponent>(Entity);
    if (!Current || Current->AuthorityEpoch == UINT64_MAX) return false;
    auto* Id = Impl->Registry->GetComponent<FReplicationComponent>(Entity);
    Id->Controller = Controller;
    ++Id->AuthorityEpoch;
    return true;
}

ECommandResult FReplicationModel::Submit(FEntity Target, std::string_view Name, const FGameplayValue& Data) noexcept
{
    auto& M = *Impl;
    using R = ECommandResult;
    if (!M.Outbox || !IsOwner(Target)) return R::WrongScope;
    const auto& Id = *M.Registry->GetComponentConst<FReplicationComponent>(Target);
    if (Resolve(Id.Object) != Target) return R::WrongScope;
    if (M.Decisions && M.Receipts.size() + M.Outbox->Pending() >= M.MaxPending) return R::WindowFull;
    for (const auto& C : M.Schema.Commands())
    {
        if (C.Name != Name || C.Direction != EReplicationDirection::OwnerToAuthority) continue;
        FBytes Bytes;
        if (!M.Schema.EncodeCommand(C.Id, Data, Bytes)) return R::Invalid;
        return M.Outbox->Submit(M.LastStep, Id.Key(C.Id), Id.AuthorityEpoch, Bytes);
    }
    return R::Invalid;
}

struct FReplicationInvocation::FPlan
{
    struct FRow { FComponentTypeDesc Type; FBytes Data; };
    std::map<FEntity, std::vector<FRow>> Rows;
    bool Invalid = false;

    bool Commit(IECSRegistry& R) const
    {
        if (Rows.empty()) return true;
        std::vector<FEcsEntityEdit> Edits;
        std::vector<FEcsComponentWrite> Writes;
        std::vector<FEntity> Output(Rows.size());
        std::size_t Count = 0;
        for (const auto& Pair : Rows) Count += Pair.second.size();
        Writes.reserve(Count);
        Edits.reserve(Rows.size());
        for (auto& [E, Values] : Rows)
        {
            const auto Start = Writes.size();
            for (const auto& V : Values) Writes.push_back({V.Type, V.Data});
            Edits.push_back({E, std::span(Writes).subspan(Start)});
        }
        return R.ApplyBatchRaw(Edits, Output);
    }
};

FReplicationInvocation::FReplicationInvocation(FEntity E, FId From, const FCommandView& C,
    std::string_view Label, FGameplayValue Params, const IECSRegistry& World, FPlan& Writes)
    : Entity(E), Sender(From), Sequence(C.Sequence), Step(C.Step), Name(Label),
      Data(std::move(Params)), Registry(World), Plan(Writes) {}

bool FReplicationInvocation::Set(FEntity E, const FGameplaySchema& Type,
    std::string_view Field, const FGameplayValue& Value) const
{
    if (Plan.Invalid) return false;
    Plan.Invalid = true;
    const auto& Desc = Type.Descriptor();
    FComponentTypeDesc Actual{};
    if (Desc.TypeId == TypeToken<FReplicationComponent>() ||
        !Registry.GetComponentDescriptorRaw(Desc.TypeId, Actual) || Actual.Size != Desc.Size ||
        Actual.Alignment != Desc.Alignment) return false;
    const auto* Original = static_cast<const std::byte*>(Registry.GetComponentConstRaw(E, Desc.TypeId));
    if (!Original) return false;
    const auto Fields = Type.Fields();
    auto It = std::ranges::find(Fields, Field, &FGameplayField::Name);
    if (It == Fields.end()) return false;
    auto& Rows = Plan.Rows[E];
    auto Found = std::ranges::find_if(Rows, [&](const auto& R){ return R.Type.TypeId == Actual.TypeId; });
    if (Found == Rows.end())
    {
        Rows.push_back({Actual, FBytes(Original, Original + Desc.Size)});
        Found = Rows.end() - 1;
    }
    Plan.Invalid = !Type.Write(Found->Data.data(), It - Fields.begin(), Value);
    return !Plan.Invalid;
}

std::optional<bool> FReplicationModel::Decide(FReplicationScope Scope, const FCommandView& Command) noexcept
{
    auto& M = *Impl;
    try
    {
        const auto E = Resolve(Command.Target.Object);
        const auto* Id = M.Registry->GetComponentConst<FReplicationComponent>(E);
        const auto Handler = M.Handlers.find(Command.Target.Domain);
        if (!Id || !Id->MayControl(Scope.Observer, Command.Target, Command.AuthorityEpoch) ||
            Handler == M.Handlers.end() || !M.VisibleWithParents(E, Scope)) return false;
        const auto* C = M.Schema.Command(Command.Target.Domain);
        FGameplayValue Data;
        if (!C || C->Direction != EReplicationDirection::OwnerToAuthority || !M.Schema.DecodeCommand(C->Id, Command.Payload, Data)) return false;
        FReplicationInvocation::FPlan Edits;
        FReplicationInvocation Invocation(E, Scope.Observer, Command, C->Name, std::move(Data), *M.Registry, Edits);
        const auto Decision = Handler->second(Invocation);
        if (Edits.Invalid) return false;
        if (Decision == EReplicationDecision::Defer) return {};
        if (Decision != EReplicationDecision::Accept) return false;
        if (!Edits.Commit(*M.Registry)) return {};
        return true;
    }
    catch (...) { return false; }
}

ECommandResult FReplicationModel::Confirm(FCommandOutbox& Out, std::span<const std::byte> Receipt,
    FCommandDecisions& Decisions) noexcept
{
    auto& M = *Impl;
    if (!M.Decisions) return Out.Confirm(Receipt, Decisions);
    if (M.Receipts.size() + Out.Pending() > M.MaxPending) return ECommandResult::Capacity;
    try { M.Receipts.reserve(M.Receipts.size() + Out.Pending()); }
    catch (...) { return ECommandResult::Capacity; }
    const auto Result = Out.Confirm(Receipt, Decisions);
    if (Result == ECommandResult::Success)
    {
        for (auto N = Decisions.First;; ++N)
        {
            M.Receipts.emplace_back(N, Decisions.Accepted(N));
            if (N == Decisions.Last) break;
        }
    }
    return Result;
}

bool FReplicationModel::Dispatch()
{
    auto& M = *Impl;
    bool Ok = true;
    try
    {
        for (auto& N : M.Pending)
        {
            if (!IsReplica(N.Change.Entity)) continue;
            if (!M.Watches[N.Index].Callback(N.Change)) { Ok = false; break; }
        }
        if (Ok) Ok = M.DeliverEvents();
        if (Ok) for (const auto& [Seq, Accepted] : M.Receipts)
            if (!M.Decisions(Seq, Accepted)) { Ok = false; break; }
    }
    catch (...) { Ok = false; }
    // A failed gameplay callback can already have visible side effects.
    // Never replay the batch. A false result terminates this gameplay run.
    M.Pending.clear();
    M.Counters.PendingChanges = 0;
    M.Receipts.clear();
    return Ok;
}
} // namespace Maho::Gameplay
