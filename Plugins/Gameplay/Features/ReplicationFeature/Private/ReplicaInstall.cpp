// Copyright (c) 2026 Maho Engine contributors.
#include "ReplicationModelInternal.h"
#include <cstring>

namespace Maho::Gameplay
{
using namespace Replica;
namespace
{
using FGroup = std::span<const FReplicationRow>;
FGroup Take(FGroup& Rest, FId Object)
{
    std::size_t Count = 0;
    while (Count < Rest.size() && Rest[Count].Key.Object == Object) ++Count;
    const auto Rows = Rest.first(Count);
    Rest = Rest.subspan(Count);
    return Rows;
}

bool Equal(FGroup Before, FGroup After)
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

bool Contains(FGroup Group, FReplicationKey Key)
{
    return std::ranges::binary_search(Group, Key, {}, &FReplicationRow::Key);
}

bool Visible(const FNotice& Notice, FGroup Image)
{
    return std::ranges::any_of(Notice.Required, [&](const auto& C) { return C.Changed && Contains(Image, C.Key); });
}

// Strip fields that left the observer's authorization set between Apply
// and Dispatch. Mutate the private queue only after successful installation.
void Redact(FNotice& Notice, FGroup Image) noexcept
{
    auto& Old = *Notice.Change.Old.TryGetMutableMap();
    auto& New = *Notice.Change.New.TryGetMutableMap();
    if (!Visible(Notice, Image)) { Notice.Required.clear(); return; }
    Notice.Change.Initial = true;
    std::size_t Keep = 0;
    for (std::size_t I = 0; I != Notice.Required.size(); ++I)
    {
        if (!Contains(Image, Notice.Required[I].Key)) continue;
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
    bool Present = false, Dirty = false;
};

// Rows are borrowed through ApplyBatchRaw. Complete every allocation and
// conversion before asking the registry to commit the plan.
struct FInstallPlan
{
    const FReplicationSchema& Schema;
    IECSRegistry& Registry;
    FId Observer;
    std::span<const FWatch> Watches;
    std::size_t Limit;
    std::vector<std::pair<FId, FReplica>> Index;
    std::vector<std::pair<std::size_t, std::size_t>> Creates;
    std::vector<FEcsEntityEdit> Edits;
    std::vector<FBytes> Data;
    std::vector<FNotice> Changes;
    std::vector<std::size_t> Changed;
    std::vector<FPatch> Components;
    std::vector<FEcsComponentWrite> Writes;
    std::vector<const void*> Removes;
    std::size_t Destroyed = 0;

    FInstallPlan(const FReplicationSchema& S, IECSRegistry& R, FId Local,
        std::span<const FWatch> List, std::size_t Space)
        : Schema(S), Registry(R), Observer(Local), Watches(List), Limit(Space) {}

    void Destroy(FEntity E)
    {
        Edits.push_back({E, {}, {}, true});
        ++Destroyed;
    }

    bool Notify(const FGameplaySchema& Type, const void* From, const void* To, FGroup Before, FGroup Next)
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
                const bool Initial = !Contains(Before, Key);
                First &= Initial;
                const auto& Name = Type.Fields()[Field].Name;
                auto A = Initial ? FGameplayValue{} : Type.Read(From, Field);
                auto B = Type.Read(To, Field);
                if ((!Initial && A.IsNull()) || B.IsNull()) return false;
                const bool Diff = Initial || !SameValue(A, B);
                Different |= Diff;
                Required.push_back({Key, Initial, Diff});
                Old.push_back({Name, std::move(A)});
                New.push_back({Name, std::move(B)});
            }
            if (!Different) continue;
            if (Changes.size() >= Limit) return false;
            Changes.push_back({I, {{}, Type.Name(), FGameplayValue::MakeMap(std::move(Old)),
                FGameplayValue::MakeMap(std::move(New)), First}, std::move(Required)});
            Changed.push_back(Index.size() - 1);
        }
        return true;
    }

    bool Patch(FEntity E, FGroup Old, FGroup Next, const FPatch& Item)
    {
        const auto& Type = *Item.Type;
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
        for (const auto& R : Next)
        {
            const auto* D = Schema.Domain(R.Key.Domain);
            if (D && D->Component == &Type && !Schema.Decode(D->Id, R.Payload, Row.data())) return false;
        }
        if (!Notify(Type, Original, Row.data(), Old, Next)) return false;
        if (!Exists || (Desc.Size && std::memcmp(Original, Row.data(), Desc.Size)))
            Writes.push_back({Desc, Row});
        return true;
    }

    bool Upsert(FEntity E, FGroup Old, FGroup Next, bool Complete)
    {
        auto Id = FReplicationComponent{Next.front().Key.Object, Next.front().Key.Generation};
        const auto Start = Writes.size(), RemoveStart = Removes.size();
        Components.clear();
        bool Private = false, Others = false;
        for (auto Group : {Old, Next})
        {
            const bool Present = Group.data() == Next.data();
            for (const auto& R : Group)
            {
                if (R.Key.Domain == Control)
                {
                    if (!Present) continue;
                    if (R.Payload.size() != 8) return false;
                    for (auto B : R.Payload) Id.AuthorityEpoch = (Id.AuthorityEpoch << 8) | std::to_integer<unsigned>(B);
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
    std::size_t Keep = 0;
    for (const auto& Notice : Pending) Keep += Visible(Notice, Next.Records);
    FInstallPlan Plan(Schema, *Registry, Local, Watches, MaxPending - Keep);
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
        auto Group = Take(After, Key.Object);
        FEntity Target;
        FGroup Existing;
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
        if ((Validate || !Equal(Existing, Group)) && !Plan.Upsert(Target, Existing, Group, Next.Complete)) return false;
    }
    if (!Before.empty()) return false;
    std::vector<FEntity> Output(Plan.Edits.size());
    Pending.reserve(Keep + Plan.Changes.size());
    if (!Registry->ApplyBatchRaw(Plan.Edits, Output)) return false;
    for (auto [Index, Edit] : Plan.Creates) Plan.Index[Index].second.Entity = Output[Edit];
    Replicas.swap(Plan.Index);
    for (auto& Notice : Pending) Redact(Notice, Next.Records);
    std::erase_if(Pending, [](const FNotice& N) { return N.Required.empty(); });
    for (std::size_t N = 0; N < Plan.Changes.size(); ++N)
    {
        auto& Notice = Plan.Changes[N];
        Notice.Change.Entity = Replicas[Plan.Changed[N]].second.Entity;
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
    return R::Success;
}
} // namespace Maho::Gameplay
