// Copyright (c) 2026 Maho Engine contributors.
#include "ReplicaReferences.h"

namespace Maho::Gameplay
{
using namespace Replica;
namespace
{
using Direction = EReplicationDirection;
using Result = ECommandResult;

bool Installed(const FReplicationSchema& Schema, FReplicationView View,
    const FReplicationComponent& Id, bool RequireGrant, FInstalledSet& Cached)
{
    if (!View.Sequence) return false;
    if (!View.Complete)
    {
        // Partial images may withhold entire branches. Resolve once per
        // stream sequence, retaining only logical IDs, never payload spans.
        if (Cached.Sequence != View.Sequence)
        {
            std::vector<FReplicationRow> Filtered;
            if (!SelectReplicas(Schema, View, Filtered)) return false;
            FInstalledSet Next{View.Sequence, {}};
            Next.Objects.reserve(Filtered.size());
            for (const auto& Row : Filtered)
                if (Next.Objects.empty() || Next.Objects.back() != Row.Key.Object)
                    Next.Objects.push_back(Row.Key.Object);
            Cached = std::move(Next);
        }
        if (!std::ranges::binary_search(Cached.Objects, Id.Object)) return false;
    }
    const auto Rows = View.Records;
    const auto It = std::ranges::lower_bound(Rows, Id.Key(0), {}, &FReplicationRow::Key);
    if (It == Rows.end() || It->Key.Object != Id.Object ||
        It->Key.Generation != Id.Generation || It->Key.Domain == Control) return false;
    if (!RequireGrant) return true;
    const auto Grant = std::ranges::lower_bound(Rows, Id.Key(Control), {}, &FReplicationRow::Key);
    if (Grant == Rows.end() || Grant->Key != Id.Key(Control) || Grant->Payload.size() != 8) return false;
    std::uint64_t Epoch = 0;
    for (auto B : Grant->Payload) Epoch = (Epoch << 8) | std::to_integer<unsigned>(B);
    return Epoch && Epoch == Id.AuthorityEpoch;
}
} // namespace

bool FReplicationModel::OnEvent(std::string_view Name, FEventHandler Handler)
{
    if (Impl->Bound || !Handler || Role() != EReplicationRole::Subscriber) return false;
    for (const auto& C : Schema().Commands())
    {
        if (C.Name != Name || C.Direction == Direction::OwnerToAuthority) continue;
        Impl->EventHandlers[C.Id].push_back(std::move(Handler));
        return true;
    }
    return false;
}

bool FReplicationModel::FImpl::CanReceive(const FPublisherPeer& Peer, FEntity E,
    const FReplicationComponent& Id, EReplicationDirection Route) const
{
    const bool Private = Route == Direction::AuthorityToOwner;
    if (Private && Id.Controller != Peer.Scope.Observer) return false;
    if (!Installed(Schema, Peer.Stream->Current(), Id, Private, Peer.Confirmed)) return false;
    return VisibleWithParents(E, Peer.Scope);
}

FEventSubmission FReplicationModel::Emit(FEntity E, std::string_view Name, const FGameplayValue& Data,
    FId Observer) noexcept try
{
    auto& M = *Impl;
    if (M.Side != EReplicationRole::Publisher || !M.Registry) return {Result::WrongScope};
    const auto Specs = M.Schema.Commands();
    const auto It = std::ranges::find(Specs, Name, &FReplicationCommand::Name);
    if (It == Specs.end() || It->Direction == Direction::OwnerToAuthority ||
        (It->Direction == Direction::AuthorityToObserver) != (Observer != 0)) return {};
    const auto* Id = M.Registry->GetComponentConst<FReplicationComponent>(E);
    if (!Id || !Id->Object || Resolve(Id->Object) != E) return {Result::WrongScope};
    FBytes Payload;
    if (!M.Schema.EncodeCommand(It->Id, Data, Payload)) return {};
    std::vector<FPublisherPeer*> Targets;
    for (auto& [PeerId, Peer] : M.Peers)
    {
        if (Observer && Observer != PeerId) continue;
        if (M.CanReceive(Peer, E, *Id, It->Direction)) Targets.push_back(&Peer);
    }
    if (Targets.empty() && It->Direction != Direction::AuthorityToRelevant) return {Result::WrongScope};

    // Fanout is atomic at admission. No callbacks or allocations other than
    // the bounded, nonthrowing journal submissions follow the first enqueue.
    const auto Grant = It->Direction == Direction::AuthorityToOwner ? Id->AuthorityEpoch : 1;
    for (std::size_t I = 0; I < Targets.size(); ++I)
    {
        auto& Target = *Targets[I];
        const auto R = Target.Events.Submit(Target.Stream->Current().Step, Id->Key(It->Id), Grant, Payload);
        if (R != Result::Success)
        {
            while (I) Targets[--I]->Events.UndoEvent();
            return {R};
        }
    }
    return {Result::Success, Targets.size()};
}
catch (...) { return {Result::Capacity}; }

const FCommandOutbox* FReplicationModel::Events(FReplicationScope S) const noexcept
{
    const auto It = Impl->Peers.find(S.Observer);
    return It != Impl->Peers.end() && It->second.Scope == S ? &It->second.Events : nullptr;
}

EReplicationResult FReplicationModel::PrepareEvent(FReplicationScope Scope,
    std::size_t Index, std::span<const std::byte>& Packet)
{
    auto& Peer = Impl->Peers.at(Scope.Observer);
    auto& Out = Peer.Events;
    const auto Next = Out.PeekEvent(Index);
    if (!Next.Payload.empty())
    {
        const auto E = Resolve(Next.Target.Object);
        const auto* Id = Impl->Registry->GetComponentConst<FReplicationComponent>(E);
        const auto* Spec = Impl->Schema.Command(Next.Target.Domain);
        const bool Private = Spec && Spec->Direction == Direction::AuthorityToOwner;
        if (!Id || !Spec || Id->Generation != Next.Target.Generation ||
            (Private && (Id->Controller != Scope.Observer || Next.AuthorityEpoch != Id->AuthorityEpoch)) ||
            !Impl->VisibleWithParents(E, Scope)) Out.CancelEvent(Index);
        else
        {
            // Partial rebuilds can temporarily remove a valid target. Sending
            // now risks delivery before its dependency chain has been installed.
            for (const bool Staged : {false, true})
            {
                const auto Image = Staged ? Peer.Stream->Staged() : Peer.Stream->Current();
                auto& Cache = Staged ? Peer.Pending : Peer.Confirmed;
                if (!Image.Sequence || Installed(Impl->Schema, Image, *Id, Private, Cache)) continue;
                if (!Image.Complete) return EReplicationResult::BasePending;
                Out.CancelEvent(Index);
                break;
            }
        }
    }
    Packet = Out.Packet(Index);
    return EReplicationResult::Success;
}

ECommandResult FReplicationModel::ConfirmEvents(FReplicationScope S, std::span<const std::byte> Receipt,
    FCommandDecisions& Decisions) noexcept
{
    auto It = Impl->Peers.find(S.Observer);
    if (It == Impl->Peers.end() || It->second.Scope != S) return Result::WrongScope;
    return It->second.Events.Confirm(Receipt, Decisions);
}

const FCommandInbox* FReplicationModel::ReceivedEvents(FReplicationScope S) const noexcept
{
    return Impl->Incoming && Impl->Local == S.Observer ? &*Impl->Incoming : nullptr;
}

ECommandResult FReplicationModel::ReceiveEvent(FReplicationScope Scope, std::span<const std::byte> Bytes) noexcept
{
    if (!ReceivedEvents(Scope)) return Result::WrongScope;
    return Impl->Incoming->Receive(Bytes);
}

bool FReplicationModel::FImpl::DeliverEvents()
{
    if (!Incoming) return true;
    for (auto Next = Incoming->Next(); Next.Sequence; Next = Incoming->Next())
    {
        const auto* Spec = Schema.Command(Next.Target.Domain);
        const auto It = std::ranges::lower_bound(Replicas, Next.Target.Object, {}, [](const auto& P){return P.first;});
        const auto E = It != Replicas.end() && It->first == Next.Target.Object &&
            It->second.Generation == Next.Target.Generation ? It->second.Entity : FEntity{};
        const auto* Id = Registry->GetComponentConst<FReplicationComponent>(E);
        auto HandlersForType = EventHandlers.find(Next.Target.Domain);
        FGameplayValue Values;
        const bool Known = Spec && HandlersForType != EventHandlers.end() &&
            Spec->Direction != Direction::OwnerToAuthority &&
            Schema.DecodeCommand(Next.Target.Domain, Next.Payload, Values);
        // An old ordered packet can already be here when a full rebuild
        // installs only the first slice. Keep it until the actor and any
        // private grant are visible, or the completed image rules them out.
        if (Known && Partial && (!Id || (Spec->Direction == Direction::AuthorityToOwner &&
            !Id->Controller)) && WaitedImages < MaxWaitImages)
        {
            const auto Generation = Retired.find(Next.Target.Object);
            if (Generation == Retired.end() || Generation->second <= Next.Target.Generation)
            {
                WaitingForTarget = true;
                break;
            }
        }
        WaitingForTarget = false;
        WaitedImages = 0;
        const bool Eligible = Id && Known && Id->Object == Next.Target.Object &&
            Id->Generation == Next.Target.Generation &&
            Registry->IsPartitionGroupActive(Registry->GetEntityPartitionGroup(E)) &&
            (Spec->Direction != Direction::AuthorityToOwner || Id->MayControl(Local, Next.Target, Next.AuthorityEpoch));
        // Advance the delivery cursor before external side effects. Like
        // OnChanged, a failed callback aborts the run and must not be retried.
        if (!Incoming->Decide(Next.Sequence, Eligible)) return false;
        if (Eligible)
        {
            FReplicationEvent Event{E, Next.Sequence, Next.Step, Spec->Name, std::move(Values)};
            for (const auto& Handler : HandlersForType->second)
                if (!Handler(Event)) return false;
        }
    }
    return true;
}
} // namespace Maho::Gameplay
