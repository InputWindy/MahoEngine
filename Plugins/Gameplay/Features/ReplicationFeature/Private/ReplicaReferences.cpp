// Copyright (c) 2026 Maho Engine contributors.
#include "ReplicaReferences.h"

#include <unordered_map>
#include <unordered_set>

namespace Maho::Gameplay
{
using namespace Replica;
namespace
{
enum class EState { Visible, Hidden, Child, Visiting };
struct FNode
{
    EState State = EState::Hidden;
    std::size_t Parent = 0;
};

// Each object has at most one parent. Resolve each edge once, iteratively,
// so a deep chain cannot exhaust the driver's stack. Cycles are never visible.
bool ResolveParents(std::vector<FNode>& Nodes)
{
    bool Acyclic = true;
    std::vector<std::size_t> Chain;
    for (std::size_t I = 0; I != Nodes.size(); ++I)
    {
        if (Nodes[I].State != EState::Child) continue;
        auto Current = I;
        Chain.clear();
        while (Nodes[Current].State == EState::Child)
        {
            Chain.push_back(Current);
            Nodes[Current].State = EState::Visiting;
            Current = Nodes[Current].Parent;
        }
        auto Result = Nodes[Current].State;
        if (Result == EState::Visiting)
        {
            Result = EState::Hidden;
            Acyclic = false;
        }
        for (auto Child : Chain) Nodes[Child].State = Result;
    }
    return Acyclic;
}

bool Allowed(const FReplicationDomain& Domain, bool Owner)
{
    return Domain.Audience == EReplicationAudience::Relevant ||
        (Domain.Audience == EReplicationAudience::Owner) == Owner;
}

bool HasProjection(const IECSRegistry& Registry, const FReplicationSchema& Schema, FEntity Entity, bool Owner)
{
    return std::ranges::any_of(Schema.Domains(), [&](const auto& Domain)
    {
        return Allowed(Domain, Owner) && Registry.HasComponentRaw(Entity, Domain.Component->Descriptor().TypeId);
    });
}

bool ParentOf(const IECSRegistry& Registry, const FReplicationSchema& Schema, FEntity Entity,
    FEntity& Parent, bool& HasComponent)
{
    if (!Schema.HasParent()) return true;
    const auto& Type = *Schema.Domain(Schema.ParentDomainId())->Component;
    const auto* Data = Registry.GetComponentConstRaw(Entity, Type.Descriptor().TypeId);
    if (!Data) return true;
    HasComponent = true;
    const auto Value = Type.Read(Data, Schema.ParentFieldIndex());
    if (!Value.IsInt()) return false;
    Parent = FEntity::Unpack(static_cast<std::uint64_t>(Value.AsInt()));
    return true;
}
} // namespace

bool FReplicationModel::FImpl::VisibleWithParents(FEntity Entity, FReplicationScope Scope) const
{
    std::unordered_set<FEntity, FEntityHasher> Seen;
    while (Entity.IsValid())
    {
        const auto* Id = Registry->GetComponentConst<FReplicationComponent>(Entity);
        if (!Id || !Id->Object || !Id->Generation ||
            !Registry->IsPartitionGroupActive(Registry->GetEntityPartitionGroup(Entity)) ||
            !InSelection(Entity, Scope) || (Relevant && !Relevant(*Registry, Entity, Scope)) ||
            !HasProjection(*Registry, Schema, Entity, Id->Controller == Scope.Observer)) return false;
        if (!Schema.HasParent()) return true;
        const auto It = Sources.find(Id->Object);
        if (It == Sources.end() || It->second.Entity != Entity || It->second.Identity.Generation != Id->Generation ||
            !Seen.insert(Entity).second) return false;
        FEntity Parent;
        bool Present = false;
        if (!ParentOf(*Registry, Schema, Entity, Parent, Present)) return false;
        if (!Parent.IsValid()) return true;
        Entity = Parent;
    }
    return false;
}

bool FReplicationModel::FImpl::ProjectReferences(std::span<FSource* const> Selection,
    FReplicationScope Scope, double Time, bool Full)
{
    // Selection and the game's relevance predicate already ran. Remove
    // entities with no permitted data, then close over the full parent chain.
    std::unordered_map<FEntity, std::size_t, FEntityHasher> ByEntity;
    ByEntity.reserve(Selection.size());
    std::vector<FNode> Nodes(Selection.size());
    std::vector<bool> NeedsRoot(Selection.size());
    for (std::size_t I = 0; I != Selection.size(); ++I)
        if (!ByEntity.emplace(Selection[I]->Entity, I).second) return false;
    for (std::size_t I = 0; I != Selection.size(); ++I)
    {
        const auto& Source = *Selection[I];
        if (!HasProjection(*Registry, Schema, Source.Entity, Source.Identity.Controller == Scope.Observer)) continue;
        FEntity Parent;
        bool Present = false;
        if (!ParentOf(*Registry, Schema, Source.Entity, Parent, Present)) return false;
        NeedsRoot[I] = Schema.HasParent() && !Present;
        if (!Parent.IsValid()) Nodes[I].State = EState::Visible;
        else if (auto It = ByEntity.find(Parent); It != ByEntity.end()) Nodes[I] = {EState::Child, It->second};
    }
    if (!ResolveParents(Nodes)) return false;

    const FReplicationSchema::FIdentify Identify = [&](FEntity Target) -> FReplicationObject
    {
        const auto It = ByEntity.find(Target);
        if (It == ByEntity.end() || Nodes[It->second].State != EState::Visible) return {};
        const auto& Id = Selection[It->second]->Identity;
        return {Id.Object, Id.Generation};
    };
    const auto Domains = Schema.Domains();
    for (std::size_t I = 0; I != Selection.size(); ++I)
    {
        if (Nodes[I].State != EState::Visible) continue;
        auto& Source = *Selection[I];
        const auto& Id = Source.Identity;
        const bool Owner = Id.Controller == Scope.Observer;
        for (std::size_t J = 0; J != Domains.size(); ++J)
        {
            const auto& D = Domains[J];
            if (!Allowed(D, Owner)) continue;
            if (!Replica::HasReferences(D))
            {
                if (!Sample(Source, D, J, Time, Full)) return false;
                continue;
            }
            // The target's visibility may change while this column stays
            // untouched. Never reuse another observer's encoded references.
            const auto* Data = Registry->GetComponentConstRaw(Source.Entity, D.Component->Descriptor().TypeId);
            if (!Data) continue;
            auto& Bytes = Source.Samples[J].Bytes;
            if (!Schema.Encode(D.Id, Data, Bytes, Identify)) return false;
            Rows.push_back({Id.Key(D.Id), Bytes, D.Priority});
            ++Counters.Encoded;
        }
        if (NeedsRoot[I]) Rows.push_back({Id.Key(Root), {}, UINT32_MAX});
        if (Owner) Rows.push_back({Id.Key(Control), Source.Grant, UINT32_MAX});
    }
    return true;
}

bool Replica::SelectReplicas(const FReplicationSchema& Schema, FReplicationView View,
    std::vector<FReplicationRow>& Out)
{
    struct FGroup
    {
        FReplicationKey Key;
        std::size_t Start;
        FReplicationObject Parent;
        bool Root = false, HasParent = false, HasData = false;
        bool Control = false, Private = false, Others = false;
    };
    std::vector<FGroup> Groups;
    const auto Rows = View.Records;
    for (std::size_t I = 0; I != Rows.size(); ++I)
    {
        const auto& [Key, Payload, Priority] = Rows[I];
        if (Groups.empty() || Groups.back().Key.Object != Key.Object) Groups.push_back({Key, I, {}});
        auto& Group = Groups.back();
        if (Key.Domain == Control)
        {
            Group.Control = true;
            if (Payload.size() != 8 || std::ranges::all_of(Payload, [](auto B){ return B == std::byte{}; }))
                return false;
        }
        else if (Schema.HasParent() && Key.Domain == Root)
        {
            if (!Payload.empty() || Group.HasParent) return false;
            Group.Root = true;
        }
        else
        {
            const auto* D = Schema.Domain(Key.Domain);
            if (!D) return false;
            Group.Private |= D->Audience == EReplicationAudience::Owner;
            Group.Others |= D->Audience == EReplicationAudience::NonOwnerRelevant;
            Group.HasData |= D->Audience != EReplicationAudience::Owner;
            if (Key.Domain == Schema.ParentDomainId())
            {
                if (Group.Root || !Schema.ReadReference(Key.Domain, Payload, Schema.ParentFieldIndex(), Group.Parent))
                    return false;
                Group.HasParent = true;
            }
        }
    }
    std::vector<FNode> Nodes(Groups.size());
    for (std::size_t I = 0; I != Groups.size(); ++I)
    {
        const auto& G = Groups[I];
        if ((G.Others && (G.Private || G.Control)) || (View.Complete && G.Private && !G.Control)) return false;
        if ((!G.HasData && !(G.Private && G.Control)) || (Schema.HasParent() && !G.Root && !G.HasParent)) continue;
        if (!G.Parent.Object) Nodes[I].State = EState::Visible;
        else
        {
            const auto It = std::ranges::lower_bound(Groups, G.Parent.Object, {},
                [](const FGroup& Item) { return Item.Key.Object; });
            if (It != Groups.end() && It->Key.Object == G.Parent.Object && It->Key.Generation == G.Parent.Generation)
                Nodes[I] = {EState::Child, static_cast<std::size_t>(It - Groups.begin())};
        }
    }
    // A partial reparenting may temporarily join two valid graphs into a
    // cycle. Withhold that whole branch until subsequent rows break the cycle.
    if (!ResolveParents(Nodes) && View.Complete) return false;
    Out.reserve(Rows.size());
    for (std::size_t I = 0; I != Groups.size(); ++I)
    {
        const bool Visible = Nodes[I].State == EState::Visible;
        if (!Visible && View.Complete) return false;
        const auto End = I + 1 == Groups.size() ? Rows.size() : Groups[I + 1].Start;
        for (auto J = Groups[I].Start; J != End; ++J)
        {
            const auto Id = Rows[J].Key.Domain;
            if (Schema.HasParent() && Id == Root) continue;
            if (Id == Control)
            {
                if (Visible) Out.push_back(Rows[J]);
                continue;
            }
            if (Visible && (Groups[I].Control || Schema.Domain(Id)->Audience != EReplicationAudience::Owner))
                Out.push_back(Rows[J]);
            else if (!Schema.ValidatePayload(Id, Rows[J].Payload)) return false;
        }
    }
    return true;
}
} // namespace Maho::Gameplay
