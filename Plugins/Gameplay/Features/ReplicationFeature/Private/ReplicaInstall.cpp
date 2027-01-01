// Copyright (c) 2026 Maho Engine contributors.
#include "ReplicaReferences.h"
#include <cstring>
#include <deque>

namespace Maho::Gameplay
{
using namespace Replica;
namespace
{
using FImageGroup = std::span<const FReplicationRow>;
FImageGroup Take(FImageGroup& Rest, FId Object)
{
    std::size_t Count = 0;
    while (Count < Rest.size() && Rest[Count].Key.Object == Object) ++Count;
    const auto Rows = Rest.first(Count);
    Rest = Rest.subspan(Count);
    return Rows;
}

bool Equal(FImageGroup Before, FImageGroup After)
{
    return std::ranges::equal(Before, After, [](const auto& A, const auto& B)
    { return A.Key == B.Key && std::ranges::equal(A.Payload, B.Payload); });
}

bool SameValue(const FGameplayValue& A, const FGameplayValue& B)
{
    if (const auto* Array = A.TryGetArray())
    {
        const auto* Other = B.TryGetArray();
        return Other && std::ranges::equal(*Array, *Other, SameValue);
    }
    return A.Storage == B.Storage;
}

bool Contains(FImageGroup Group, FReplicationKey Key)
{
    return std::ranges::binary_search(Group, Key, {}, &FReplicationRow::Key);
}

FId GrantOf(FImageGroup Image, FReplicationKey Key)
{
    Key.Domain = Control;
    const auto It = std::ranges::lower_bound(Image, Key, {}, &FReplicationRow::Key);
    if (It == Image.end() || It->Key != Key || It->Payload.size() != 8) return 0;
    FId Grant = 0;
    for (auto B : It->Payload) Grant = (Grant << 8) | std::to_integer<unsigned>(B);
    return Grant;
}

bool Retained(const FNotice::FCondition& Field, FImageGroup Image)
{
    return Contains(Image, Field.Key) && (!Field.Grant || GrantOf(Image, Field.Key) == Field.Grant);
}

bool ContainsObject(FImageGroup Group, FReplicationObject Target)
{
    const auto It = std::ranges::lower_bound(Group, FReplicationKey{Target.Object, Target.Generation, 0},
        {}, &FReplicationRow::Key);
    return It != Group.end() && It->Key.Object == Target.Object && It->Key.Generation == Target.Generation;
}

using FIndex = std::vector<std::pair<FId, FReplica>>;
FEntity Find(const FIndex& Index, FReplicationObject Target)
{
    const auto It = std::lower_bound(Index.begin(), Index.end(), Target.Object,
        [](const auto& Pair, FId Id) { return Pair.first < Id; });
    return It != Index.end() && It->first == Target.Object && It->second.Generation == Target.Generation
        ? It->second.Entity : FEntity{};
}

bool Visible(const FNotice& Notice, FImageGroup Image)
{
    return std::ranges::any_of(Notice.Required, [&](const auto& C) { return C.Changed && Retained(C, Image); });
}

// Strip fields that left the observer's authorization set between Apply
// and Dispatch. Mutate the private queue only after successful installation.
void Redact(FNotice& Notice, FImageGroup Image, const FWatch& Watch, const IECSRegistry& Registry) noexcept
{
    auto& Old = *Notice.Change.Old.TryGetMutableMap();
    auto& New = *Notice.Change.New.TryGetMutableMap();
    if (!Visible(Notice, Image)) { Notice.Required.clear(); return; }
    Notice.Change.Initial = true;
    std::size_t Keep = 0;
    for (std::size_t I = 0; I != Notice.Required.size(); ++I)
    {
        if (!Retained(Notice.Required[I], Image)) continue;
        // A previous notification may outlive the local target of an entity
        // reference. Never dispatch its old handle, even in the Old snapshot.
        const auto Fields = Watch.Type->Fields();
        const auto It = std::ranges::find(Fields, New[I].Key, &FGameplayField::Name);
        if (It != Fields.end() && It->Kind == EGameplayScalar::Entity)
        {
            for (auto* Value : {&Old[I].Value, &New[I].Value})
            {
                if (Value->IsInt() && Value->AsInt() &&
                    !Registry.IsAlive(FEntity::Unpack(static_cast<std::uint64_t>(Value->AsInt()))))
                    *Value = FGameplayValue::MakeInt(0);
            }
        }
        Notice.Change.Initial &= Notice.Required[I].Initial;
        if (I != Keep)
        {
            Old[Keep] = std::move(Old[I]);
            New[Keep] = std::move(New[I]);
            Notice.Required[Keep] = Notice.Required[I];
        }
        ++Keep;
    }
    Old.resize(Keep);
    New.resize(Keep);
    Notice.Required.resize(Keep);
}

struct FPatch
{
    const FGameplaySchema* Type;
    bool Present = false, Dirty = false, Deferred = false;
};

// Rows are borrowed through ApplyBatchRaw. Only fields pointing to a new
// entity need tentative handles. Their setters run on staged ECS rows.
struct FInstallPlan
{
    const FReplicationSchema& Schema;
    IECSRegistry& Registry;
    FId Observer;
    std::span<const FWatch> Watches;
    std::size_t Limit;
    const FIndex& PreviousIndex;
    FImageGroup BeforeImage, NextImage;
    std::vector<FNotice>& Pending;
    std::size_t Keep;
    FIndex Index;
    std::vector<std::pair<std::size_t, std::size_t>> Creates;
    std::vector<FEcsEntityEdit> Edits;
    std::vector<FBytes> Data;
    struct FChange
    {
        std::size_t ObjectIndex, Order;
        FNotice Notice;
    };
    std::vector<FChange> Changes;
    std::vector<FPatch> Components;
    std::vector<FEcsComponentWrite> Writes;
    std::vector<const void*> Removes;
    std::size_t Destroyed = 0;
    std::size_t Order = 0;
    struct FDeferred
    {
        FInstallPlan& Plan;
        const FGameplaySchema& Type;
        FBytes Original;
        FImageGroup Old, Next;
        std::size_t ObjectIndex, PatchOrder;
    };
    std::deque<FDeferred> Deferred; // stable callback contexts as rows are appended
    bool HasHandles = false;

    FInstallPlan(const FReplicationSchema& S, IECSRegistry& R, FId Local,
        std::span<const FWatch> List, std::size_t Space, const FIndex& Previous,
        FImageGroup Before, FImageGroup After, std::vector<FNotice>& Queue, std::size_t Retained)
        : Schema(S), Registry(R), Observer(Local), Watches(List), Limit(Space),
          PreviousIndex(Previous), BeforeImage(Before), NextImage(After), Pending(Queue), Keep(Retained) {}

    void Destroy(FEntity E)
    {
        Edits.push_back({E, {}, {}, true});
        ++Destroyed;
    }

    bool Notify(const FGameplaySchema& Type, const void* From, const void* To, FImageGroup Before, FImageGroup Next,
        std::size_t ObjectIndex, std::size_t PatchOrder)
    {
        for (std::size_t I = 0; I < Watches.size(); ++I)
        {
            const auto& W = Watches[I];
            if (W.Type != &Type) continue;
            FScriptMap Old, New;
            std::vector<FNotice::FCondition> Required;
            bool First = true, Different = false;
            for (const auto& [Field, Domain] : W.Fields)
            {
                auto Key = Next.front().Key;
                Key.Domain = Domain;
                if (!Contains(Next, Key)) continue;
                const auto Grant = Schema.Domain(Domain)->Audience == EReplicationAudience::Owner
                    ? GrantOf(Next, Key) : 0;
                const bool Initial = !Contains(Before, Key) || (Grant && Grant != GrantOf(Before, Key));
                First &= Initial;
                const auto& Name = Type.Fields()[Field].Name;
                auto A = Initial ? FGameplayValue{} : Type.Read(From, Field);
                auto B = Type.Read(To, Field);
                if ((!Initial && A.IsNull()) || B.IsNull()) return false;
                const bool Diff = Initial || !SameValue(A, B);
                Different |= Diff;
                Required.push_back({Key, Initial, Diff, Grant});
                Old.push_back({Name, std::move(A)});
                New.push_back({Name, std::move(B)});
            }
            if (!Different) continue;
            if (Changes.size() >= Limit) return false;
            Changes.push_back({ObjectIndex, PatchOrder, {I, {{}, Type.Name(), FGameplayValue::MakeMap(std::move(Old)),
                FGameplayValue::MakeMap(std::move(New)), First}, std::move(Required)}});
        }
        return true;
    }

    bool Decode(const FGameplaySchema& Type, const void* Original, void* Row, FImageGroup Old,
        FImageGroup Next, std::size_t ObjectIndex, std::size_t PatchOrder)
    {
        for (const auto& R : Next)
        {
            const auto* D = Schema.Domain(R.Key.Domain);
            if (!D || D->Component != &Type) continue;
            if (!Schema.Decode(D->Id, R.Payload, Row, [this](FReplicationObject Target)
            {
                if (HasHandles) return Find(Index, Target);
                return ContainsObject(NextImage, Target) ? Find(PreviousIndex, Target) : FEntity{};
            })) return false;
        }
        return Notify(Type, Original, Row, Old, Next, ObjectIndex, PatchOrder);
    }

    static bool Resolve(void* Raw, std::span<const FEntity> Handles, std::span<std::byte> Row) noexcept try
    {
        auto& Item = *static_cast<FDeferred*>(Raw);
        auto& Plan = Item.Plan;
        if (!Plan.HasHandles)
        {
            for (auto [Index, Edit] : Plan.Creates) Plan.Index[Index].second.Entity = Handles[Edit];
            Plan.HasHandles = true;
        }
        if (!Plan.Decode(Item.Type, Item.Original.data(), Row.data(), Item.Old, Item.Next,
            Item.ObjectIndex, Item.PatchOrder)) return false;
        if (&Item == &Plan.Deferred.back())
        {
            // Preserve the normal object/component/watch order when some
            // notifications could only be built after handles were assigned.
            std::ranges::sort(Plan.Changes, {}, [](const FChange& Change)
            { return std::pair{Change.Order, Change.Notice.Index}; });
            Plan.Pending.reserve(Plan.Keep + Plan.Changes.size());
        }
        return true;
    }
    catch (...) { return false; }

    bool Patch(FEntity E, FImageGroup Old, FImageGroup Next, const FPatch& Item)
    {
        const auto& Type = *Item.Type;
        const auto PatchOrder = Order++;
        const auto& Desc = Type.Descriptor();
        const bool Exists = E.IsValid() && Registry.HasComponentRaw(E, Desc.TypeId);
        if (!Item.Present)
        {
            if (!Exists) return false;
            Removes.push_back(Desc.TypeId);
            return true;
        }
        const auto* Original = Exists ? Registry.GetComponentConstRaw(E, Desc.TypeId) : nullptr;
        auto& Row = Data.emplace_back(Desc.Size);
        FBytes Defaults;
        if (Exists)
        {
            if (Desc.Size) std::memcpy(Row.data(), Original, Desc.Size);
            // A revoked domain must not linger in a component kept alive by
            // another domain. Preserve all other fields, including local ones.
            for (auto& R : Old)
            {
                const auto* D = Schema.Domain(R.Key.Domain);
                if (!D || D->Component != &Type || Contains(Next, R.Key)) continue;
                Defaults.resize(Desc.Size);
                if (!Type.Initialize(Defaults.data())) return false;
                for (auto Field : Schema.Indices(D->Id))
                    if (!Type.Write(Row.data(), Field, Type.Read(Defaults.data(), Field))) return false;
            }
        }
        else
        {
            if (!Type.Initialize(Row.data())) return false;
        }
        if (Item.Deferred)
        {
            // The registry may move its own storage during batch preparation.
            FBytes Snapshot;
            if (Exists && !Watches.empty())
            {
                Snapshot.resize(Desc.Size);
                std::memcpy(Snapshot.data(), Original, Desc.Size);
            }
            Deferred.push_back({*this, Type, std::move(Snapshot), Old, Next, Index.size() - 1, PatchOrder});
            Writes.push_back({Desc, Row, Resolve, &Deferred.back()});
            return true;
        }
        if (!Decode(Type, Original, Row.data(), Old, Next, Index.size() - 1, PatchOrder)) return false;
        if (!Exists || (Desc.Size && std::memcmp(Original, Row.data(), Desc.Size)))
            Writes.push_back({Desc, Row});
        return true;
    }

    bool Upsert(FEntity E, FImageGroup Old, FImageGroup Next, bool Complete)
    {
        auto Id = FReplicationComponent{Next.front().Key.Object, Next.front().Key.Generation};
        const auto Start = Writes.size(), RemoveStart = Removes.size();
        Components.clear();
        bool Private = false, Others = false;
        // A new grant starts an observation even if all owner bytes are
        // unchanged. Control is the last domain in each sorted object group.
        const bool Renewed = !Watches.empty() && !Old.empty() && Old.back().Key.Domain == Control &&
            Next.back().Key.Domain == Control && !std::ranges::equal(Old.back().Payload, Next.back().Payload);
        for (auto Group : {Old, Next})
        {
            const bool Present = Group.data() == Next.data();
            for (const auto& R : Group)
            {
                if (R.Key.Domain == Control)
                {
                    if (!Present) continue;
                    Id.AuthorityEpoch = GrantOf(Next, R.Key);
                    if (!Id.AuthorityEpoch) return false;
                    Id.Controller = Observer;
                    continue;
                }
                const auto* D = Schema.Domain(R.Key.Domain);
                if (!D) return false;
                if (Present)
                {
                    Private |= D->Audience == EReplicationAudience::Owner;
                    Others |= D->Audience == EReplicationAudience::NonOwnerRelevant;
                }
                auto It = std::ranges::find(Components, D->Component, &FPatch::Type);
                if (It == Components.end())
                {
                    Components.push_back({D->Component});
                    It = Components.end() - 1;
                }
                It->Present |= Present;
                It->Dirty |= Renewed && D->Audience == EReplicationAudience::Owner;
                if (Present && Schema.HasReferences())
                {
                    // The wire field may be unchanged while its target has
                    // just arrived, disappeared or changed generation.
                    const auto Fields = Schema.Indices(D->Id);
                    for (std::size_t I = 0; I != D->Fields.size(); ++I)
                    {
                        if (D->Fields[I].Reference == EReplicationReference::None) continue;
                        FReplicationObject Target;
                        if (!Schema.ReadReference(D->Id, R.Payload, Fields[I], Target)) return false;
                        if (!Target.Object) continue;
                        const bool Before = ContainsObject(BeforeImage, Target);
                        const bool After = ContainsObject(NextImage, Target);
                        It->Dirty |= Before != After;
                        It->Deferred |= !Before && After;
                    }
                }
                const auto Other = Present ? Old : Next;
                const auto Match = std::ranges::lower_bound(Other, R.Key, {}, &FReplicationRow::Key);
                It->Dirty |= Match == Other.end() || Match->Key != R.Key ||
                    !std::ranges::equal(R.Payload, Match->Payload);
            }
        }
        if ((Others && (Id.Controller || Private)) || (Complete && Private && !Id.Controller) ||
            (Complete && Next.size() == 1 && Id.Controller)) return false;
        if (!E.IsValid()) Creates.emplace_back(Index.size() - 1, Edits.size());
        const auto* Previous = E.IsValid() ? Registry.GetComponentConst<FReplicationComponent>(E) : nullptr;
        if (E.IsValid() && (!Previous || Previous->Object != Id.Object || Previous->Generation != Id.Generation))
            return false;
        if (!Previous || Previous->Controller != Id.Controller || Previous->AuthorityEpoch != Id.AuthorityEpoch)
        {
            auto& Bytes = Data.emplace_back(sizeof(Id));
            std::memcpy(Bytes.data(), &Id, sizeof(Id));
            Writes.push_back({MakeComponentDesc<FReplicationComponent>(), Bytes});
        }
        for (const auto& Item : Components)
            if (Item.Dirty && !Patch(E, Old, Next, Item)) return false;
        if (Start == Writes.size() && RemoveStart == Removes.size()) return true;
        Edits.push_back({E, std::span(Writes).subspan(Start), std::span(Removes).subspan(RemoveStart)});
        return true;
    }
};
} // namespace

bool FReplicationModel::FImpl::Install(FReplicationView Old, FReplicationView Next, bool Closing)
{
    const bool Validate = Next.Complete && !Old.Complete;
    if (!Closing && !Validate && Equal(Old.Records, Next.Records)) return true;
    std::vector<FReplicationRow> VisibleOld, VisibleNext;
    std::map<FId, std::uint32_t> NewGenerations;
    std::vector<std::pair<std::uint32_t*, std::uint32_t>> Advances;
    // A hand-assigned ID can re-enter after a visibility gap, but never
    // in an earlier incarnation. Include rows waiting for a grant or parent.
    const auto CheckGeneration = [&](FReplicationKey Key)
    {
        if (Key.Object >= Automatic) return Key.Generation == 1;
        const auto It = Retired.find(Key.Object);
        if (It == Retired.end()) NewGenerations.emplace(Key.Object, Key.Generation);
        else if (It->second > Key.Generation) return false;
        else if (It->second < Key.Generation) Advances.emplace_back(&It->second, Key.Generation);
        return true;
    };
    // An incomplete stream image can retain an owner domain without its
    // grant. Its bytes belong to the transport baseline only. Filter both
    // sides of a transition so the eventual grant produces an initial write.
    const bool FilterImages = !Closing && (Schema.HasReferences() || !Next.Complete || (Old.Sequence && !Old.Complete));
    if (FilterImages)
    {
        if (!SelectReplicas(Schema, Old, VisibleOld) || !SelectReplicas(Schema, Next, VisibleNext)) return false;
        auto Remaining = Next.Records;
        while (!Remaining.empty())
        {
            const auto Key = Remaining.front().Key;
            if (!CheckGeneration(Key)) return false;
            Take(Remaining, Key.Object);
        }
        Old.Records = VisibleOld;
        Next.Records = VisibleNext;
    }
    std::size_t Keep = 0;
    for (const auto& Notice : Pending) Keep += Visible(Notice, Next.Records);
    FInstallPlan Plan(Schema, *Registry, Local, Watches, MaxPending - Keep, Replicas,
        Old.Records, Next.Records, Pending, Keep);
    auto Before = Old.Records, After = Next.Records;
    // At most one identity write per object plus one per new domain. The
    // spans stored in Edits must stay valid even as the plan grows.
    Plan.Writes.reserve(2 * After.size());
    Plan.Removes.reserve(Before.size());
    Plan.Index.reserve(After.size());
    std::size_t I = 0;
    while (I < Replicas.size() || !After.empty())
    {
        if (I < Replicas.size() && (After.empty() || Replicas[I].first < After.front().Key.Object))
        {
            const auto& [Id, Prev] = Replicas[I++];
            if (!Closing && Take(Before, Id).empty()) return false;
            Plan.Destroy(Prev.Entity);
            continue;
        }
        const auto Key = After.front().Key;
        if (!FilterImages && !CheckGeneration(Key)) return false;
        auto IncomingRows = Take(After, Key.Object);
        FEntity Target;
        FImageGroup Existing;
        if (I < Replicas.size() && Replicas[I].first == Key.Object)
        {
            const auto Prev = Replicas[I++].second;
            Existing = Take(Before, Key.Object);
            if (Existing.empty() || Prev.Generation > Key.Generation) return false;
            if (Prev.Generation == Key.Generation) Target = Prev.Entity;
            else
            {
                Plan.Destroy(Prev.Entity);
                Existing = {};
            }
        }
        Plan.Index.emplace_back(Key.Object, FReplica{Target, Key.Generation});
        if ((Validate || Schema.HasReferences() || !Equal(Existing, IncomingRows)) &&
            !Plan.Upsert(Target, Existing, IncomingRows, Next.Complete)) return false;
    }
    if (!Before.empty()) return false;
    std::vector<FEntity> Output(Plan.Edits.size());
    Pending.reserve(Keep + Plan.Changes.size());
    if (!Registry->ApplyBatchRaw(Plan.Edits, Output)) return false;
    if (Closing) Retired.clear();
    else
    {
        Retired.merge(NewGenerations);
        for (const auto& [Generation, NextValue] : Advances) *Generation = NextValue;
    }
    for (auto [Index, Edit] : Plan.Creates) Plan.Index[Index].second.Entity = Output[Edit];
    Replicas.swap(Plan.Index);
    for (auto& Notice : Pending) Redact(Notice, Next.Records, Watches[Notice.Index], *Registry);
    std::erase_if(Pending, [](const FNotice& N) { return N.Required.empty(); });
    for (auto& Change : Plan.Changes)
    {
        auto& Notice = Change.Notice;
        Notice.Change.Entity = Replicas[Change.ObjectIndex].second.Entity;
        if (Schema.HasReferences()) Redact(Notice, Next.Records, Watches[Notice.Index], *Registry);
        Pending.push_back(std::move(Notice));
    }
    Counters.Created += Plan.Creates.size();
    Counters.Destroyed += Plan.Destroyed;
    Counters.Updated += Plan.Edits.size() - Plan.Creates.size() - Plan.Destroyed;
    Counters.PendingChanges = Pending.size();
    return true;
}

EReplicationResult FReplicationModel::Apply(FReplicationScope, IReplicationStream& Stream,
    std::span<const std::byte> Packet)
{
    using R = EReplicationResult;
    auto Result = Stream.Stage(Packet);
    if (Result != R::Success) return Result;
    struct FContext { FImpl& Model; FReplicationView Old, Next; bool Capacity = false; };
    FContext Context{*Impl, Stream.Current(), Stream.Staged()};
    Result = Stream.Commit([](void* Raw) noexcept
    {
        auto& C = *static_cast<FContext*>(Raw);
        try { return C.Model.Install(C.Old, C.Next); }
        catch (...) { C.Capacity = true; return false; }
    }, &Context);
    if (Result != R::Success)
    {
        Stream.Discard();
        return Context.Capacity ? R::Capacity : Result;
    }
    Impl->LastStep = Context.Next.Step;
    Impl->Partial = !Context.Next.Complete;
    if (Impl->WaitingForTarget && Impl->WaitedImages < Impl->MaxWaitImages) ++Impl->WaitedImages;
    return R::Success;
}
} // namespace Maho::Gameplay
