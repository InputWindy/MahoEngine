// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ECS/IECS.h>
#include <algorithm>
#include <unordered_set>
#include <vector>

namespace Maho::Detail
{

// Driver only, after joining the relevant columns. Final membership at this
// boundary wins, including a remove/add of the same component within a tick.
// Release before accepting new members so a full backend can swap partitions.
template <CComponent... Required, typename TBindings, typename TRelease>
bool RetireBindings(const IECSRegistry& Registry, std::uint64_t Cursor, bool& Rescan,
                    TBindings& Bindings, TRelease&& Release, std::size_t* Checks = nullptr)
{
    if (Bindings.empty()) { return true; }
    const auto Keep = [&](FEntity E)
    {
        return (Registry.HasComponent<Required>(E) && ...)
            && Registry.IsPartitionGroupActive(Registry.GetEntityPartitionGroup(E));
    };
    // Slot reuse can affect collision tie breaks and work ordering. Retire in
    // the same order for a sparse read and an overflow/visibility rescan.
    std::vector<FEntity> Retired;
    if (!Rescan)
    {
        if (Cursor == Registry.GetLifecycleEventSequence()) { return true; }
        std::vector<FEcsLifecycleEvent> Events;
        if constexpr (sizeof...(Required) == 1) { Registry.ReadComponentRemovals<Required...>(Cursor, Events, &Rescan); }
        else { Registry.ReadLifecycleEvents(Cursor, Events, nullptr, &Rescan); }
        if (!Rescan)
        {
            for (const auto& Event : Events)
            {
                if (Event.EventType == EEcsLifecycleEventType::ComponentRemoved
                    && ((Event.ComponentTypeId != TypeToken<Required>()) && ...)) { continue; }
                if (Checks) { ++*Checks; }
                if (Bindings.contains(Event.Entity) && !Keep(Event.Entity)) { Retired.push_back(Event.Entity); }
            }
        }
    }
    if (Rescan)
    {
        if (Checks) { *Checks += Bindings.size(); }
        for (const auto& Entry : Bindings)
        {
            if (!Keep(Entry.first)) { Retired.push_back(Entry.first); }
        }
    }
    std::sort(Retired.begin(), Retired.end());
    for (const auto E : Retired)
    {
        const auto It = Bindings.find(E);
        if (It == Bindings.end()) { continue; } // Multiple removals for one entity.
        if (!Release(It->second)) { return false; }
        Bindings.erase(It);
    }
    return true;
}

// Changed filters in one ECS query are conjunctive. Union separate column
// queries before taking writable access, so our own outputs never feed back
// into this pass. No view or address survives the current structural epoch.
template <CComponent... Inputs>
void CollectChangedChunks(const FEntityQueryBuilder& Query, std::uint64_t Version,
                          std::size_t PreviousRows, std::vector<FEntityChunkView>& Out)
{
    Out.clear();
    if (!Version || !PreviousRows) { Query.CollectChunks(Out); return; }
    std::vector<FEntityChunkView> Batch;
    std::unordered_set<const FEntity*> Selected;
    bool Dense = false;
    const auto Collect = [&]<typename T>()
    {
        if (Dense) { return; }
        FEntityQueryBuilder(Query).WithChangedSinceVersion<T>(Version).CollectChunks(Batch);
        if (Batch.empty()) { return; }
        std::size_t Rows = 0;
        for (const auto& Chunk : Batch) { Rows += Chunk.Count(); }
        if (Rows >= PreviousRows) { Dense = true; return; }
        if (Out.empty()) { Out.swap(Batch); return; }
        if (Out.size() == 1 && Batch.size() == 1 && Out.front().Entities == Batch.front().Entities) { return; }
        if (Selected.empty())
        {
            for (const auto& Chunk : Out) { Selected.insert(Chunk.Entities); }
        }
        for (const auto& Chunk : Batch) { Selected.insert(Chunk.Entities); }
    };
    (Collect.template operator()<Inputs>(), ...);
    if (Dense) { Query.CollectChunks(Out); }
    else if (!Selected.empty())
    {
        // Preserve the order of an unfiltered query, including when two
        // different types changed on disjoint chunks.
        Query.CollectChunks(Out);
        std::erase_if(Out, [&](const auto& Chunk) { return !Selected.contains(Chunk.Entities); });
    }
}

} // namespace Maho::Detail
