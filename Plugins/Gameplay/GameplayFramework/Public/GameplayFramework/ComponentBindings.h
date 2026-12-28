// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/ComponentChanges.h>
#include <span>
#include <unordered_map>
#include <vector>

namespace Maho
{

/// Counts for one completed update. Evaluated includes independent backend instances.
/// InputRows is the number of rows visited in changed chunks, not the number of edits.
struct FComponentSyncStats
{
    std::size_t RetirementChecks = 0;
    std::size_t InputRows = 0;
    std::size_t Evaluated = 0;
    std::size_t Readbacks = 0;
    std::size_t WrittenRows = 0;
};

/// Join changed ECS rows with a backend's changed handles. Storage scales with managed
/// bindings, even if an independent backend allocates sparse slot numbers. Only one
/// managed handle may occupy a slot. No pointers to component storage are retained.
template <typename THandle>
class TBindingOutputs
{
    struct FOwner
    {
        FEntity Entity;
        THandle Handle;
        bool Selected = false;
    };

    // Rehash preserves element addresses. Retirements precede row selection.
    std::unordered_map<std::uint32_t, FOwner> Owners;
    std::vector<FOwner*> Rows;

    void Select(FOwner& Owner)
    {
        if (Owner.Selected) { return; }
        Rows.push_back(&Owner);
        Owner.Selected = true;
    }

public:
    TBindingOutputs() = default;
    TBindingOutputs(const TBindingOutputs&) = delete;
    TBindingOutputs& operator=(const TBindingOutputs&) = delete;

    [[nodiscard]] bool Retire(THandle Handle)
    {
        const auto It = Owners.find(Handle.Index);
        if (It == Owners.end() || It->second.Handle != Handle || It->second.Selected) { return false; }
        Owners.erase(It);
        return true;
    }

    /// Include externally edited rows even if no backend transition follows. A new
    /// binding or a same-tick component replacement may require initial writeback.
    [[nodiscard]] bool Include(FEntity Entity, THandle Handle)
    {
        auto& Owner = Owners.try_emplace(Handle.Index, FOwner{Entity, Handle}).first->second;
        if (Owner.Entity != Entity || Owner.Handle != Handle) { return false; }
        Select(Owner);
        return true;
    }

    template <typename TPublish>
    [[nodiscard]] bool Publish(std::span<const THandle> Advanced, TPublish&& Write)
    {
        if (Rows.size() != Owners.size())
        {
            for (const auto Handle : Advanced)
            {
                const auto It = Owners.find(Handle.Index);
                if (It == Owners.end()) { continue; } // Standalone instance.
                if (It->second.Handle != Handle) { return false; }
                Select(It->second);
            }
        }
        for (auto* Owner : Rows)
        {
            if (!Write(Owner->Entity, Owner->Handle)) { return false; }
            Owner->Selected = false;
        }
        Rows.clear();
        return true;
    }
};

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
    [[nodiscard]] bool Synchronize(bool& Changed, TRelease&& Release, TApply&& Apply,
                                   FComponentSyncStats* Stats = nullptr)
    {
        Changed = false;
        if (Stats) { *Stats = {}; }
        if (LastVersion == Registry.GetComponentWriteVersion()) { return true; }
        // Release slots before applying a replacement partition, even at full capacity.
        // Only visibility changes and a wrapped removal ring require a binding scan.
        bool Rescan = LastVisibility != Registry.GetVisibilityVersion();
        if (!Detail::RetireBindings<T>(Registry, Cursor, Rescan, Entries, Release,
            Stats ? &Stats->RetirementChecks : nullptr)) { return false; }

        if (!LastVersion) { Entries.reserve(Registry.Query().WithAll<T>().Count()); }
        bool Ok = true;
        Registry.Query().WithChangedSinceVersion<T>(LastVersion).ForEach([&](FEntity Entity, const T& Component)
        {
            if (!Ok) { return; }
            Changed = true;
            if (Stats) { ++Stats->InputRows; }
            Ok = Apply(Entity, Component, Entries[Entity]);
        });
        return Ok;
    }

    void Commit() noexcept
    {
        LastVersion = Registry.GetComponentWriteVersion();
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
