// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Component-agnostic ECS <-> SpatialAccel synchronization bridge (`TSpatialSyncBridge`).
///        Projects supply their own bounds component type and optional extractor/layer functor;
///        the engine bridge handles ECS lifecycle tombstone draining, partition-group activation
///        gating, sparse `WithChangedSinceVersion<TBoundsComp>` scanning, proxy handle tracking,
///        and LWC origin-rebase shifting with ZERO hard-coded ECS components.
#pragma once

#include <Core/Diagnostics/Fatal.h>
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
/// Bind and sync on the driver thread with exclusive access. The registry and index must
/// outlive the binding. Unbind before either is destroyed. Only this bridge's handles
/// are removed, so unrelated proxies may share the index.
/// `SyncFromRegistry(ExtractAabb, ExtractLayerBits)` invokes:
///   - `FAabb3 ExtractAabb(const TBoundsComp&)` or `ExtractAabb(FEntity, const TBoundsComp&)`
///     to read the relative world AABB. An empty box excludes this entity from the index.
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
///   - Force a full scan when independently changing the layer source or externally replacing
///     tracked handles. An idle registry and unchanged index count cannot reveal slot reuse.
template <CComponent TBoundsComp>
class TSpatialSyncBridge
{
public:
    TSpatialSyncBridge() = default;
    TSpatialSyncBridge(const TSpatialSyncBridge&) = delete;
    TSpatialSyncBridge& operator=(const TSpatialSyncBridge&) = delete;

    void Bind(IECSRegistry& InRegistry, ISpatialIndex& InIndex)
    {
        Unbind();
        Registry = &InRegistry;
        Index = &InIndex;
        LifecycleCursor = InRegistry.GetLifecycleEventSequence();
    }

    void Unbind() noexcept
    {
        try { ClearTracking(); }
        catch (...)
        {
            ReportError("Spatial backend failed during unbind");
            EntityToProxy.clear();
            bHasCompletedSync = false;
        }
        Registry = nullptr;
        Index = nullptr;
        LifecycleCursor = 0;
    }

    /// @brief Applies a rebase to the whole index. Skip this if the owning feature already shifted it.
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
    ///        Uses ECS write versions to skip unchanged bounds chunks.
    template <typename TExtractAabbFn, typename TExtractLayerFn>
        requires (!std::is_same_v<std::remove_cvref_t<TExtractLayerFn>, bool>)
    bool SyncFromRegistry(TExtractAabbFn&& ExtractAabb, TExtractLayerFn&& ExtractLayerBits,
        bool bForceFullScan = false)
    {
        if (Registry == nullptr || Index == nullptr) { return false; }

        const std::uint64_t CurrentWriteVersion = Registry->GetComponentWriteVersion();
        bool bUseSparse = !bForceFullScan && bHasCompletedSync;
        const auto VisibilityVersion = Registry->GetVisibilityVersion();
        const bool IndexChanged = Index->GetStats().RemovalVersion != LastRemovalVersion;
        if (bUseSparse && !IndexChanged && CurrentWriteVersion == LastSyncedWriteVersion)
        {
            LastVisitedCount = 0;
            bLastSyncWasSparse = true;
            return true;
        }

        // A throwing extractor or backend must leave the next sync on the full-scan path.
        bHasCompletedSync = false;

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

        // Clock and unrelated column writes do not invalidate handles. A partition switch
        // or external index reset can replace all handles while keeping the same live count.
        if (!bUseSparse || IndexChanged || LastVisibilityVersion != VisibilityVersion)
        {
            for (auto It = EntityToProxy.begin(); It != EntityToProxy.end(); )
            {
                const FChunkGroupId Grp = Registry->GetEntityPartitionGroup(It->first);
                if (!Registry->IsAlive(It->first) || !Registry->IsPartitionGroupActive(Grp))
                {
                    (void)Index->Remove(It->second);
                    It = EntityToProxy.erase(It);
                }
                else if (!Index->IsValid(It->second))
                {
                    // The index may have been reset without a corresponding ECS write.
                    It = EntityToProxy.erase(It);
                    bUseSparse = false;
                }
                else
                {
                    ++It;
                }
            }
        }

        // 3. Insert / update active entities carrying TBoundsComp.
        //    Sparse mode scans ONLY chunks whose TBoundsComp column was written after `LastSyncedWriteVersion`.
        std::size_t VisitedCount = 0;
        bool bComplete = true;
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
                FAabb3 WorldAabb;
                if constexpr (std::is_invocable_v<TExtractAabbFn&, FEntity, const TBoundsComp&>)
                {
                    WorldAabb = ExtractAabb(Entity, Bounds);
                }
                else { WorldAabb = ExtractAabb(Bounds); }
                auto It = EntityToProxy.find(Entity);
                if (!WorldAabb.IsValid())
                {
                    if (It != EntityToProxy.end())
                    {
                        (void)Index->Remove(It->second);
                        EntityToProxy.erase(It);
                    }
                    return;
                }
                const std::uint64_t LayerBits = ExtractLayerBits(ConstReg, Entity, Bounds);
                if (It != EntityToProxy.end())
                {
                    if (Index->SetLayerBits(It->second, LayerBits)
                        && Index->Update(It->second, WorldAabb) != ESpatialUpdateResult::InvalidHandleOrBounds)
                    {
                        return;
                    }
                    (void)Index->Remove(It->second);
                }
                // Reserve tracking storage before publishing a proxy to the shared index.
                auto& Handle = EntityToProxy[Entity];
                Handle = Index->Insert(WorldAabb, Entity.Pack(), LayerBits);
                if (!Handle.IsValid())
                {
                    EntityToProxy.erase(Entity);
                    bComplete = false;
                }
            });
        }

        LastVisitedCount       = VisitedCount;
        bLastSyncWasSparse     = bUseSparse;
        LastSyncedWriteVersion = CurrentWriteVersion;
        LastRemovalVersion     = Index->GetStats().RemovalVersion;
        LastVisibilityVersion  = VisibilityVersion;
        bHasCompletedSync      = bComplete;
        return bComplete;
    }

    template <typename TExtractAabbFn>
        requires (!std::is_same_v<std::remove_cvref_t<TExtractAabbFn>, bool>)
    bool SyncFromRegistry(TExtractAabbFn&& ExtractAabb, bool bForceFullScan = false)
    {
        return SyncFromRegistry(
            std::forward<TExtractAabbFn>(ExtractAabb),
            [](const IECSRegistry&, FEntity, const TBoundsComp&) noexcept -> std::uint64_t { return 1ull; },
            bForceFullScan);
    }

    void ClearTracking()
    {
        if (Index != nullptr)
        {
            for (const auto& Entry : EntityToProxy)
            {
                (void)Index->Remove(Entry.second);
            }
        }
        EntityToProxy.clear();
        LastSyncedWriteVersion = 0;
        LastRemovalVersion     = 0;
        LastVisibilityVersion  = 0;
        bHasCompletedSync      = false;
        LastVisitedCount       = 0;
        bLastSyncWasSparse     = false;
        if (Registry != nullptr)
        {
            LifecycleCursor = Registry->GetLifecycleEventSequence();
        }
    }

    template <typename TExtractAabbFn, typename TExtractLayerFn>
    bool FullResync(TExtractAabbFn&& ExtractAabb, TExtractLayerFn&& ExtractLayerBits)
    {
        ClearTracking();
        return SyncFromRegistry(
            std::forward<TExtractAabbFn>(ExtractAabb),
            std::forward<TExtractLayerFn>(ExtractLayerBits),
            true);
    }

    template <typename TExtractAabbFn>
    bool FullResync(TExtractAabbFn&& ExtractAabb)
    {
        ClearTracking();
        return SyncFromRegistry(std::forward<TExtractAabbFn>(ExtractAabb), true);
    }

    [[nodiscard]] FSpatialProxyHandle FindProxy(FEntity Entity) const noexcept
    {
        const auto It = EntityToProxy.find(Entity);
        return It != EntityToProxy.end() && Index->IsValid(It->second) ? It->second : KInvalidSpatialProxy;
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
    std::uint64_t  LastRemovalVersion     = 0;
    std::uint64_t  LastVisibilityVersion  = 0;
    bool           bHasCompletedSync      = false;
    std::size_t    LastVisitedCount       = 0;
    bool           bLastSyncWasSparse     = false;
    std::unordered_map<FEntity, FSpatialProxyHandle, FEntityHasher> EntityToProxy;
};

} // namespace Maho
