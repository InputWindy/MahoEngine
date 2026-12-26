// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ECS/IECS.h>
#include <unordered_map>
#include <vector>

namespace Maho
{

/// One attachment, one active binding per entity carrying T. Only tick-boundary state matters.
/// The driver joins conflicting jobs first. Call Commit after writing back outputs.
/// Callbacks must not change ECS structure.
/// The owner handles teardown, including any partially applied state on failure.
template <CComponent T, typename TBinding>
class TComponentBindings
{
public:
    explicit TComponentBindings(const IECSRegistry& InRegistry) : Registry(InRegistry) {}
    TComponentBindings(const TComponentBindings&) = delete;
    TComponentBindings& operator=(const TComponentBindings&) = delete;

    [[nodiscard]] const TBinding* Find(FEntity Entity) const noexcept
    {
        const auto It = Entries.find(Entity);
        return It != Entries.end() ? &It->second : nullptr;
    }

    template <typename TRelease, typename TApply>
    [[nodiscard]] bool Synchronize(bool& Changed, TRelease&& Release, TApply&& Apply)
    {
        Changed = false;
        if (LastVersion == Registry.GetWriteVersion()) { return true; }
        // Release slots before applying a replacement partition, even at full capacity.
        // Only visibility changes and a wrapped removal ring require a binding scan.
        bool Rescan = LastVisibility != Registry.GetVisibilityVersion();
        if (!Rescan && !Entries.empty() && Cursor != Registry.GetLifecycleEventSequence())
        {
            std::vector<FEcsLifecycleEvent> Removed;
            Registry.ReadComponentRemovals<T>(Cursor, Removed, &Rescan);
            if (!Rescan)
            {
                for (const auto& Event : Removed)
                {
                    const auto It = Entries.find(Event.Entity);
                    // A remove/add within one tick keeps its binding unless the input
                    // explicitly requests a restart. Ring size cannot alter behavior.
                    if (It == Entries.end() || Registry.HasComponent<T>(Event.Entity)) { continue; }
                    if (!Release(It->second)) { return false; }
                    Entries.erase(It);
                }
            }
        }
        if (Rescan)
        {
            for (auto It = Entries.begin(); It != Entries.end(); )
            {
                if (Registry.HasComponent<T>(It->first)
                    && Registry.IsPartitionGroupActive(Registry.GetEntityPartitionGroup(It->first)))
                {
                    ++It;
                    continue;
                }
                if (!Release(It->second)) { return false; }
                It = Entries.erase(It);
            }
        }

        if (!LastVersion) { Entries.reserve(Registry.Query().WithAll<T>().Count()); }
        bool Ok = true;
        Registry.Query().WithChangedSinceVersion<T>(LastVersion).ForEach([&](FEntity Entity, const T& Component)
        {
            if (!Ok) { return; }
            Changed = true;
            Ok = Apply(Component, Entries[Entity]);
        });
        return Ok;
    }

    void Commit() noexcept
    {
        LastVersion = Registry.GetWriteVersion();
        LastVisibility = Registry.GetVisibilityVersion();
        Cursor = Registry.GetLifecycleEventSequence();
    }

private:
    const IECSRegistry& Registry;
    std::uint64_t LastVersion = 0;
    std::uint64_t LastVisibility = 0;
    std::uint64_t Cursor = 0;
    std::unordered_map<FEntity, TBinding, FEntityHasher> Entries;
};

} // namespace Maho
