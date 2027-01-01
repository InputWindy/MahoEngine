// Copyright (c) 2026 Maho Engine contributors.
#include "ReplicaReferences.h"
#include <GameplaySchema/GameplayFields.h>

namespace Maho::Gameplay
{
using namespace Replica;

namespace
{
// The last holder may regain the same object between projections. A delta
// can otherwise inherit data under a new grant, or retry the old packet
// forever in a one-slot window. Inspect the transport image, including
// private rows in an incomplete slice waiting for their control record.
bool MayHavePriorGrant(const IReplicationStream& Stream, const FReplicationSchema& Schema,
    const FReplicationComponent& Id)
{
    const auto CarriesGrantData = [&](FReplicationView Image)
    {
        const auto Rows = Image.Records;
        auto It = std::ranges::lower_bound(Rows, Id.Key(0), {}, &FReplicationRow::Key);
        for (; It != Rows.end() && It->Key.Object == Id.Object && It->Key.Generation == Id.Generation; ++It)
        {
            if (It->Key.Domain == Control) return true;
            const auto* Domain = Schema.Domain(It->Key.Domain);
            if (Domain && Domain->Audience == EReplicationAudience::Owner) return true;
        }
        return false;
    };
    const auto Current = Stream.Current();
    const auto Pending = Stream.Staged();
    // A withdrawn intermediate image can still be acknowledged and become
    // the base, even if neither endpoint currently carries private data.
    return CarriesGrantData(Current) || CarriesGrantData(Pending) ||
        (Pending.Sequence > Current.Sequence && Pending.Sequence - Current.Sequence > Stream.Outstanding());
}
} // namespace

// Rebuild the identity index only after ECS column or membership edits.
// Automatic identifiers are never recycled. Project-assigned identifiers
// are in the low half and must advance generation when changing incarnation.
bool FReplicationModel::FImpl::RefreshIdentities()
{
    const void* const Key = TypeToken<FReplicationComponent>();
    FEntityQueryDesc Q{};
    Q.WithAll = {&Key, 1};
    Q.bIncludeInactive = true;
    if (Indexed && LastLifecycle == Registry->GetLifecycleEventSequence() &&
        LastVisibility == Registry->GetVisibilityVersion())
    {
        const FChangeFilterDesc Identity{Key, LastWrite, true};
        Q.ChangedFilters = {&Identity, 1};
        Registry->QueryChunksConstRaw(Q, Chunks);
        if (Chunks.empty()) return true;
        Q.ChangedFilters = {};
    }
    Registry->QueryChunksConstRaw(Q, Chunks);
    for (auto& Pair : Sources) Pair.second.Found = false;
    const auto Domains = Schema.Domains();
    // Validate all identities first. A bad duplicate cannot overwrite a
    // previously published incarnation or consume automatic IDs on retry.
    struct FUpdate
    {
        FSource* Source;
        FReplicationComponent Identity;
        FEntity Entity;
        bool Active, Initialize;
    };
    std::vector<FUpdate> Changes;
    std::map<FId, FSource> New;
    std::map<FId, std::uint32_t> Tombstones;
    auto Next = NextObject;
    for (const auto& Chunk : Chunks)
    {
        for (const auto Entity : Chunk.GetEntities())
        {
            auto Id = *Registry->GetComponentConst<FReplicationComponent>(Entity);
            const bool Fresh = !Id.Object;
            if (Fresh)
            {
                if (!Next) return false;
                Id.Object = Next++;
                Id.Generation = 1;
            }
            else if (!Id.Generation) return false;
            auto It = Sources.find(Id.Object);
            FSource* Source;
            if (It == Sources.end())
            {
                if (!Fresh && Id.Object >= Automatic) return false;
                const auto Old = Retired.find(Id.Object);
                if (Old != Retired.end() && Id.Generation <= Old->second) return false;
                const auto [Node, Added] = New.try_emplace(Id.Object);
                if (!Added) return false;
                Source = &Node->second;
                Source->Samples.resize(Domains.size());
            }
            else
            {
                Source = &It->second;
                const auto& Prev = Source->Identity;
                if (Source->Found || Id.Generation < Prev.Generation) return false;
                if (Id.Generation != Prev.Generation)
                {
                    if (Id.Object >= Automatic) return false;
                }
                else
                {
                    if (Source->Entity != Entity || Id.AuthorityEpoch < Prev.AuthorityEpoch ||
                        (Id.Controller != Prev.Controller && Id.AuthorityEpoch == Prev.AuthorityEpoch)) return false;
                    if (Source->Active == Chunk.bActive && Id.AuthorityEpoch == Prev.AuthorityEpoch)
                    {
                        Source->Found = true;
                        continue;
                    }
                }
            }
            Source->Found = true;
            const bool Initialize = Fresh || !Id.AuthorityEpoch;
            if (!Id.AuthorityEpoch) Id.AuthorityEpoch = 1;
            Changes.push_back({Source, Id, Entity, Chunk.bActive, Initialize});
        }
    }
    for (const auto& [Object, Source] : Sources)
        if (!Source.Found && Object < Automatic)
            Tombstones.emplace(Object, Source.Identity.Generation);
    for (const auto& Change : Changes)
    {
        const auto& Id = Change.Identity;
        if (Change.Initialize) *Registry->GetComponent<FReplicationComponent>(Change.Entity) = Id;
        if (Id.Object < Automatic) Retired.erase(Id.Object);
        auto& Source = *Change.Source;
        if (Id.Controller && Source.Identity.Generation == Id.Generation &&
            Source.Identity.AuthorityEpoch != Id.AuthorityEpoch)
        {
            // Refresh is shared. Another observer may project first, so the
            // obligation belongs to the affected stream until Build succeeds.
            const auto Peer = Peers.find(Id.Controller);
            if (Peer != Peers.end() && MayHavePriorGrant(*Peer->second.Stream, Schema, Id))
                Peer->second.RenewGrant = true;
        }
        for (auto& Sample : Source.Samples) Sample.Bytes.clear();
        for (unsigned I = 0; I != 8; ++I)
            Source.Grant[I] = static_cast<std::byte>((Id.AuthorityEpoch >> (56 - 8 * I)) & 255);
        Source.Entity = Change.Entity;
        Source.Identity = Id;
        Source.Active = Change.Active;
    }
    NextObject = Next;
    for (auto& [Observer, Peer] : Peers)
    {
        if (!Peer.Selection) continue;
        Peer.Selection->Resolved.clear();
        Peer.Selection->Valid = false;
    }
    std::erase_if(Sources, [](const auto& Pair) { return !Pair.second.Found; });
    Sources.merge(New);
    Retired.merge(Tombstones);
    return true;
}

bool FReplicationModel::FImpl::Refresh()
{
    if (Indexed && LastWrite == Registry->GetComponentWriteVersion()) return true;
    if (!RefreshIdentities()) return false;

    // Dirty state persists until sampled, including when all observers are
    // currently filtered out. An absent component must withdraw immediately.
    if (Indexed)
    {
        const void* const Key = TypeToken<FReplicationComponent>();
        const auto Domains = Schema.Domains();
        FEntityQueryDesc Q{};
        Q.bIncludeInactive = true;
        for (std::size_t I = 0; I != Domains.size(); ++I)
        {
            const void* Types[]{Key, Domains[I].Component->Descriptor().TypeId};
            const FChangeFilterDesc Filter{Types[1], LastWrite, true};
            Q.WithAll = Types;
            Q.ChangedFilters = {&Filter, 1};
            Chunks.clear();
            Registry->QueryChunksConstRaw(Q, Chunks);
            for (const auto& Chunk : Chunks)
                for (const auto E : Chunk.GetEntities())
                {
                    const auto* Id = Registry->GetComponentConst<FReplicationComponent>(E);
                    Sources.at(Id->Object).Samples[I].Dirty = true;
                }
        }
    }
    Chunks.clear();
    LastWrite = Registry->GetComponentWriteVersion();
    LastLifecycle = Registry->GetLifecycleEventSequence();
    LastVisibility = Registry->GetVisibilityVersion();
    Indexed = true;
    return true;
}

bool FReplicationModel::SetCandidates(FGroup Select, FGather Collect)
{
    if (Impl->Bound || Role() != EReplicationRole::Publisher || !Select || !Collect) return false;
    Impl->SelectGroup = std::move(Select);
    Impl->Gather = std::move(Collect);
    return true;
}

bool FReplicationModel::FImpl::InSelection(FEntity E, FReplicationScope Scope) const
{
    if (!Gather) return true;
    const auto It = Peers.find(Scope.Observer);
    if (It == Peers.end() || !It->second.Selection) return false;
    const auto& Selection = *It->second.Selection;
    if (Selection.Key != SelectGroup(Scope) ||
        !std::ranges::binary_search(Selection.Entities, E, std::less<>{})) return false;
    const auto Write = Registry->GetComponentWriteVersion();
    const auto Current = [&](const FSelection& Item)
    {
        return Item.Valid && Item.Key == Selection.Key && Item.Step == ProjectionStep && Item.Write == Write;
    };
    if (Current(Selection)) return true;
    // A different peer may already have advanced this group. Recheck
    // membership without mutating the registry or publishing a new image.
    for (const auto& [Id, Peer] : Peers)
        if (Peer.Selection && Current(*Peer.Selection))
            return std::ranges::binary_search(Peer.Selection->Entities, E, std::less<>{});
    std::vector<FEntity> Updated;
    return Gather(*Registry, Selection.Key, Updated) && std::ranges::find(Updated, E) != Updated.end();
}

bool FReplicationModel::FImpl::Select(FReplicationScope Scope, FId Step)
{
    auto& Peer = Peers.at(Scope.Observer);
    auto Previous = std::move(Peer.Selection);
    const auto Key = SelectGroup(Scope);
    if (!Key.Group) return false;
    // Storage is bounded by active peers. Share a sorted, de-duplicated
    // broad phase only while both the source snapshot and query match.
    for (const auto& [Observer, Other] : Peers)
    {
        const auto& Item = Observer == Scope.Observer ? Previous : Other.Selection;
        if (Item && Item->Valid && Item->Key == Key && Item->Step == Step && Item->Write == LastWrite)
        {
            Peer.Selection = Item;
            ++Counters.SharedSelections;
            return true;
        }
    }
    auto Item = std::make_shared<FSelection>();
    Item->Key = Key;
    Item->Step = Step;
    Item->Write = LastWrite;
    if (!Gather(*Registry, Key, Item->Entities)) return false;
    auto& List = Item->Entities;
    std::sort(List.begin(), List.end());
    List.erase(std::unique(List.begin(), List.end()), List.end());
    Item->Resolved.reserve((std::min)(List.size(), Sources.size()));
    for (const auto Entity : List)
    {
        const auto* Id = Registry->GetComponentConst<FReplicationComponent>(Entity);
        if (!Id) continue;
        const auto It = Sources.find(Id->Object);
        if (It != Sources.end() && It->second.Entity == Entity) Item->Resolved.push_back(&It->second);
    }
    Item->Valid = true;
    Peer.Selection = std::move(Item);
    ++Counters.Gathers;
    return true;
}

bool FReplicationModel::ProtectWatermark(std::uint32_t Domain, std::string_view Grant, std::string_view Value)
{
    const auto* D = Schema().Domain(Domain);
    if (Role() != EReplicationRole::Publisher || Impl->Bound || !D || Grant == Value ||
        D->Audience != EReplicationAudience::Owner || Replica::HasReferences(*D)) return false;
    FImpl::FWatermark Indices{SIZE_MAX, SIZE_MAX};
    for (const auto Index : Schema().Indices(Domain))
    {
        const auto& F = D->Component->Fields()[Index];
        if (F.Kind != EGameplayScalar::UInt64 || !F.Writable) continue;
        if (F.Name == Grant) Indices.Grant = Index;
        if (F.Name == Value) Indices.Value = Index;
    }
    return Indices.Grant != SIZE_MAX && Indices.Value != SIZE_MAX &&
        Impl->Watermarks.emplace(Domain, Indices).second;
}

bool FReplicationModel::FImpl::Sample(FSource& Source, const FReplicationDomain& D, std::size_t I,
    double Time, bool Full)
{
    auto& Value = Source.Samples[I];
    const auto& Desc = D.Component->Descriptor();
    const auto* Row = Registry->GetComponentConstRaw(Source.Entity, Desc.TypeId);
    if (!Row && (Desc.Size || !Registry->HasComponentRaw(Source.Entity, Desc.TypeId)))
    {
        Value.Bytes.clear();
        return true;
    }
    if (Value.Bytes.empty() || Full || (Value.Dirty &&
        (!D.Frequency || Time < Value.Time || (Time - Value.Time) * D.Frequency >= 1.0 - 1e-7)))
    {
        FBytes Masked;
        if (const auto It = Watermarks.find(D.Id); It != Watermarks.end())
        {
            const auto [Grant, Through] = It->second;
            const auto Epoch = D.Component->Read(Row, Grant);
            if (!Epoch.IsString()) return false;
            if (Epoch.AsString() != GameplayFields::ToScalar(Source.Identity.AuthorityEpoch).AsString())
            {
                const auto* Begin = static_cast<const std::byte*>(Row);
                Masked.assign(Begin, Begin + Desc.Size);
                const auto Zero = GameplayFields::ToScalar(FId{0});
                if (!D.Component->Write(Masked.data(), Grant, Zero) ||
                    !D.Component->Write(Masked.data(), Through, Zero) ||
                    D.Component->Read(Masked.data(), Grant).AsString() != Zero.AsString() ||
                    D.Component->Read(Masked.data(), Through).AsString() != Zero.AsString()) return false;
                Row = Masked.data();
            }
        }
        if (!Schema.Encode(D.Id, Row, Value.Bytes)) return false;
        Value.Time = Time;
        Value.Dirty = false;
        ++Counters.Encoded;
    }
    else ++Counters.Reused;
    Rows.push_back({Source.Identity.Key(D.Id), Value.Bytes, D.Priority});
    return true;
}

EReplicationResult FReplicationModel::Project(FReplicationScope Scope, IReplicationStream& Stream,
    std::uint64_t Step, double Time, std::size_t Budget, bool Full) try
{
    using R = EReplicationResult;
    auto& M = *Impl;
    auto& Stats = M.Counters;
    Stats.Projected = Stats.Encoded = Stats.Reused = Stats.Visited = 0;
    M.Rows.clear();
    M.Chunks.clear();
    M.GatheredRefs.clear();
    if (!M.Refresh()) return R::Invalid;
    const auto Domains = Schema().Domains();
    const bool References = Schema().HasReferences();
    auto Visit = [&](FSource& Source)
    {
        ++Stats.Visited;
        if (!Source.Active || (M.Relevant && !M.Relevant(*M.Registry, Source.Entity, Scope))) return true;
        if (References)
        {
            M.GatheredRefs.push_back(&Source);
            return true;
        }
        const auto& Id = Source.Identity;
        const bool Owner = Id.Controller == Scope.Observer;
        const auto Start = M.Rows.size();
        for (std::size_t I = 0; I != Domains.size(); ++I)
        {
            const auto& D = Domains[I];
            if ((D.Audience == EReplicationAudience::Owner && !Owner) ||
                (D.Audience == EReplicationAudience::NonOwnerRelevant && Owner)) continue;
            if (!M.Sample(Source, D, I, Time, Full)) return false;
        }
        if (Owner && M.Rows.size() != Start)
            M.Rows.push_back({Id.Key(Control), Source.Grant, UINT32_MAX});
        return true;
    };
    if (M.Gather)
    {
        M.ProjectionStep = Step;
        if (!M.Select(Scope, Step)) return R::Invalid;
        for (auto* Source : M.Peers.at(Scope.Observer).Selection->Resolved)
            if (!Visit(*Source)) return R::Invalid;
    }
    else for (auto& Pair : M.Sources) if (!Visit(Pair.second)) return R::Invalid;
    if (References && !M.ProjectReferences(M.GatheredRefs, Scope, Time, Full)) return R::Invalid;
    Stats.Projected = M.Rows.size();
    auto& Peer = M.Peers.at(Scope.Observer);
    const auto Result = Stream.BuildRows(Step, M.Rows, Budget, Full || Peer.RenewGrant);
    if (Result == R::Success) Peer.RenewGrant = false;
    M.Rows.clear();
    return Result;
}
catch (const std::bad_alloc&) { return EReplicationResult::Capacity; }
catch (...) { return EReplicationResult::Invalid; }
} // namespace Maho::Gameplay
