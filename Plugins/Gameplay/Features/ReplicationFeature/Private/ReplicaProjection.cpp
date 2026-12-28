// Copyright (c) 2026 Maho Engine contributors.
#include "ReplicationModelInternal.h"

namespace Maho::Gameplay
{
using namespace Replica;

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
        for (auto& Sample : Source.Samples) Sample.Bytes.clear();
        for (unsigned I = 0; I != 8; ++I)
            Source.Grant[I] = static_cast<std::byte>((Id.AuthorityEpoch >> (56 - 8 * I)) & 255);
        Source.Entity = Change.Entity;
        Source.Identity = Id;
        Source.Active = Change.Active;
    }
    NextObject = Next;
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

EReplicationResult FReplicationModel::Project(FReplicationScope Scope, IReplicationStream& Stream,
    std::uint64_t Step, double Time, std::size_t Budget, bool Full) try
{
    using R = EReplicationResult;
    auto& M = *Impl;
    auto& Stats = M.Counters;
    Stats.Projected = Stats.Encoded = Stats.Reused = 0;
    M.Rows.clear();
    M.Chunks.clear();
    if (!M.Refresh()) return R::Invalid;
    const auto Domains = Schema().Domains();
    for (auto& Pair : M.Sources)
    {
        auto& Source = Pair.second;
        if (!Source.Active || (M.Relevant && !M.Relevant(*M.Registry, Source.Entity, Scope))) continue;
        const auto& Id = Source.Identity;
        const bool Owner = Id.Controller == Scope.Observer;
        const auto Start = M.Rows.size();
        for (std::size_t I = 0; I != Domains.size(); ++I)
        {
            const auto& D = Domains[I];
            auto& Sample = Source.Samples[I];
            if ((D.Audience == EReplicationAudience::Owner && !Owner) ||
                (D.Audience == EReplicationAudience::NonOwnerRelevant && Owner)) continue;
            const auto& Desc = D.Component->Descriptor();
            const auto* Row = M.Registry->GetComponentConstRaw(Source.Entity, Desc.TypeId);
            if (!Row && (Desc.Size || !M.Registry->HasComponentRaw(Source.Entity, Desc.TypeId)))
            {
                Sample.Bytes.clear();
                continue;
            }
            if (Sample.Bytes.empty() || Full || (Sample.Dirty &&
                (!D.Frequency || Time < Sample.Time || (Time - Sample.Time) * D.Frequency >= 1.0 - 1e-7)))
            {
                if (!M.Schema.Encode(D.Id, Row, Sample.Bytes)) return R::Invalid;
                Sample.Time = Time;
                Sample.Dirty = false;
                ++Stats.Encoded;
            }
            else ++Stats.Reused;
            M.Rows.push_back({Id.Key(D.Id), Sample.Bytes, D.Priority});
        }
        if (Owner && M.Rows.size() != Start)
            M.Rows.push_back({Id.Key(Control), Source.Grant, UINT32_MAX});
    }
    Stats.Projected = M.Rows.size();
    const auto Result = Stream.BuildRows(Step, M.Rows, Budget, Full);
    M.Rows.clear();
    return Result;
}
catch (const std::bad_alloc&) { return EReplicationResult::Capacity; }
catch (...) { return EReplicationResult::Invalid; }
} // namespace Maho::Gameplay
