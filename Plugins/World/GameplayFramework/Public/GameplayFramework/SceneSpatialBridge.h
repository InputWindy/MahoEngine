// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Component-agnostic ECS <-> SpatialAccel synchronization bridge (`TSpatialSyncBridge`).
///        Projects supply their own bounds component type and optional extractor/layer functor;
///        the engine bridge handles ECS lifecycle tombstone draining, partition-group activation
///        gating, sparse `WithChanged<TBoundsComp>` dirty-chunk scanning, proxy handle tracking,
///        and LWC origin-rebase shifting with ZERO hard-coded ECS components.
#pragma once

#include <ECS/IECS.h>
#include <SpatialAccel/ISpatialAccel.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Header-only generic bridge keeping an `ISpatialIndex` in sync with any project-defined
///        ECS bounds component `TBoundsComp`.
///
/// `TBoundsComp` can be any trivially copyable ECS component chosen by the project.
/// `SyncFromRegistry(ExtractAabb, ExtractLayerBits)` invokes:
///   - `FAabb3 ExtractAabb(const TBoundsComp&)` to read the D2 relative world AABB;
///   - `std::uint64_t ExtractLayerBits(const IECSRegistry&, FEntity, const TBoundsComp&)` (optional, defaults to `1ull`).
///
/// Sparse Incremental Sync:
///   - First sync after `Bind()` / `ClearTracking()` / `FullResync()` performs a full active-entity
///     scan so zero entities are ever missed.
///   - Every subsequent sync chains `.WithChangedSinceVersion<TBoundsComp>(LastSyncedWriteVersion)`,
///     comparing against the monotonic per-chunk column `LastWriteVersions` rather than frame numbers.
///     This both skips untouched static chunks (e.g. buildings, terrain props, ore fields in separate
///     archetypes) in O(1) AND accurately captures entities created/mutated between `Tick()` calls or
///     across multiple sync passes within the same frame.
///   - Optional `SyncFromRegistry(..., /*bForceFullScan=*/true)` allows callers whose layer extractor
///     depends on a separate component modified independently of `TBoundsComp` to request a full sweep.
template <CComponent TBoundsComp>
class TSpatialSyncBridge
{
public:
    void Bind(IECSRegistry& InRegistry, ISpatialIndex& InIndex)
    {
        Registry               = &InRegistry;
        Index                  = &InIndex;
        LifecycleCursor        = InRegistry.GetLifecycleEventSequence();
        LastSyncedWriteVersion = 0;
        bHasCompletedSync      = false;
        LastVisitedCount       = 0;
        bLastSyncWasSparse     = false;
        EntityToProxy.clear();
    }

    void Unbind()
    {
        if (Index != nullptr)
        {
            Index->Clear();
        }
        EntityToProxy.clear();
        Registry               = nullptr;
        Index                  = nullptr;
        LastSyncedWriteVersion = 0;
        bHasCompletedSync      = false;
        LastVisitedCount       = 0;
        bLastSyncWasSparse     = false;
    }

    /// @brief Applies origin rebase events to the spatial index.
    /// @return `true` if `ShiftOrigin` succeeded without needing a full resync; `false` if caller
    ///         should invoke `FullResync(...)` after updating project world bounds.
    [[nodiscard]] bool ApplyOriginRebase(const FVec3d& TotalDelta, bool bRingOverflowed)
    {
        if (Index == nullptr) { return true; }
        if (bRingOverflowed || !Index->ShiftOrigin(TotalDelta))
        {
            ClearTracking();
            return false;
        }
        return true;
    }

    /// @brief Reclaims proxies for destroyed entities / removed `TBoundsComp` / inactive partition
    ///        groups, and inserts or updates active ones using project-supplied extractors.
    ///        Uses ECS `WithChanged<TBoundsComp>(LastSyncedFrame)` automatically when steady-state
    ///        frame tracking allows sparse scanning.
    template <typename TExtractAabbFn, typename TExtractLayerFn>
        requires (!std::is_same_v<std::remove_cvref_t<TExtractLayerFn>, bool>)
    void SyncFromRegistry(TExtractAabbFn&& ExtractAabb, TExtractLayerFn&& ExtractLayerBits,
        bool bForceFullScan = false)
    {
        if (Registry == nullptr || Index == nullptr) { return; }

        const std::uint64_t CurrentWriteVersion = Registry->GetWriteVersion();
        const bool bUseSparse = !bForceFullScan && bHasCompletedSync;
        // Removals, Clear and chunk activation changes all advance the registry version.
        // Avoid walking the entire proxy map when an idle world has no writes.
        if (bUseSparse && CurrentWriteVersion == LastSyncedWriteVersion)
        {
            LastVisitedCount = 0;
            bLastSyncWasSparse = true;
            return;
        }

        // 1. Drain ECS tombstones for deleted entities or removed TBoundsComp.
        std::vector<FEcsLifecycleEvent> Events;
        bool bOverflowed = false;
        (void)Registry->ReadComponentRemovals<TBoundsComp>(LifecycleCursor, Events, &bOverflowed);

        if (bOverflowed)
        {
            for (auto It = EntityToProxy.begin(); It != EntityToProxy.end(); )
            {
                if (!Registry->IsAlive(It->first) || !Registry->HasComponent<TBoundsComp>(It->first))
                {
                    (void)Index->Remove(It->second);
                    It = EntityToProxy.erase(It);
                }
                else
                {
                    ++It;
                }
            }
        }
        else
        {
            for (const FEcsLifecycleEvent& Ev : Events)
            {
                auto It = EntityToProxy.find(Ev.Entity);
                if (It != EntityToProxy.end())
                {
                    (void)Index->Remove(It->second);
                    EntityToProxy.erase(It);
                }
            }
        }

        // 2. Remove proxies whose chunk group became inactive (frozen cells must not be spatially hit).
        for (auto It = EntityToProxy.begin(); It != EntityToProxy.end(); )
        {
            const FChunkGroupId Grp = Registry->GetEntityPartitionGroup(It->first);
            if (!Registry->IsAlive(It->first) || !Registry->IsPartitionGroupActive(Grp))
            {
                (void)Index->Remove(It->second);
                It = EntityToProxy.erase(It);
            }
            else
            {
                ++It;
            }
        }

        // 3. Insert / update active entities carrying TBoundsComp.
        //    Sparse mode scans ONLY chunks whose TBoundsComp column was written after `LastSyncedWriteVersion`.
        std::size_t VisitedCount = 0;
        if (!bUseSparse || CurrentWriteVersion > LastSyncedWriteVersion)
        {
            const IECSRegistry& ConstReg = *Registry;
            FEntityQueryBuilder Query = ConstReg.Query();
            if (bUseSparse)
            {
                Query.WithChangedSinceVersion<TBoundsComp>(LastSyncedWriteVersion);
            }

            Query.ForEach([&](FEntity Entity, const TBoundsComp& Bounds)
            {
                ++VisitedCount;
                const FAabb3 WorldAabb = ExtractAabb(Bounds);
                if (!WorldAabb.IsValid()) { return; }
                const std::uint64_t LayerBits = ExtractLayerBits(ConstReg, Entity, Bounds);

                auto It = EntityToProxy.find(Entity);
                if (It == EntityToProxy.end())
                {
                    const FSpatialProxyHandle Handle = Index->Insert(WorldAabb, Entity.Pack(), LayerBits);
                    if (Handle.IsValid())
                    {
                        EntityToProxy.emplace(Entity, Handle);
                    }
                }
                else
                {
                    (void)Index->SetLayerBits(It->second, LayerBits);
                    (void)Index->Update(It->second, WorldAabb);
                }
            });
        }

        LastVisitedCount       = VisitedCount;
        bLastSyncWasSparse     = bUseSparse;
        LastSyncedWriteVersion = CurrentWriteVersion;
        bHasCompletedSync      = true;
    }

    template <typename TExtractAabbFn>
        requires (!std::is_same_v<std::remove_cvref_t<TExtractAabbFn>, bool>)
    void SyncFromRegistry(TExtractAabbFn&& ExtractAabb, bool bForceFullScan = false)
    {
        SyncFromRegistry(
            std::forward<TExtractAabbFn>(ExtractAabb),
            [](const IECSRegistry&, FEntity, const TBoundsComp&) noexcept -> std::uint64_t { return 1ull; },
            bForceFullScan);
    }

    void ClearTracking()
    {
        if (Index != nullptr) { Index->Clear(); }
        EntityToProxy.clear();
        LastSyncedWriteVersion = 0;
        bHasCompletedSync      = false;
        LastVisitedCount       = 0;
        bLastSyncWasSparse     = false;
        if (Registry != nullptr)
        {
            LifecycleCursor = Registry->GetLifecycleEventSequence();
        }
    }

    template <typename TExtractAabbFn, typename TExtractLayerFn>
    void FullResync(TExtractAabbFn&& ExtractAabb, TExtractLayerFn&& ExtractLayerBits)
    {
        ClearTracking();
        SyncFromRegistry(
            std::forward<TExtractAabbFn>(ExtractAabb),
            std::forward<TExtractLayerFn>(ExtractLayerBits),
            true);
    }

    template <typename TExtractAabbFn>
    void FullResync(TExtractAabbFn&& ExtractAabb)
    {
        ClearTracking();
        SyncFromRegistry(std::forward<TExtractAabbFn>(ExtractAabb), true);
    }

    [[nodiscard]] FSpatialProxyHandle FindProxy(FEntity Entity) const noexcept
    {
        const auto It = EntityToProxy.find(Entity);
        return (It != EntityToProxy.end()) ? It->second : KInvalidSpatialProxy;
    }

    [[nodiscard]] std::size_t   GetTrackedProxyCount() const noexcept { return EntityToProxy.size(); }
    [[nodiscard]] std::size_t   GetLastVisitedEntityCount() const noexcept { return LastVisitedCount; }
    [[nodiscard]] bool          WasLastSyncSparse() const noexcept { return bLastSyncWasSparse; }
    [[nodiscard]] std::uint64_t GetLastSyncedWriteVersion() const noexcept { return LastSyncedWriteVersion; }

private:
    IECSRegistry*  Registry               = nullptr;
    ISpatialIndex* Index                  = nullptr;
    std::uint64_t  LifecycleCursor        = 0;
    std::uint64_t  LastSyncedWriteVersion = 0;
    bool           bHasCompletedSync      = false;
    std::size_t    LastVisitedCount       = 0;
    bool           bLastSyncWasSparse     = false;
    std::unordered_map<FEntity, FSpatialProxyHandle, FEntityHasher> EntityToProxy;
};

} // namespace Maho
