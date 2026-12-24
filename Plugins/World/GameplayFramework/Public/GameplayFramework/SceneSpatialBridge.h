// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Component-agnostic ECS <-> SpatialAccel synchronization bridge (`TSpatialSyncBridge`).
///        Projects supply their own bounds component type and optional extractor/layer functor;
///        the engine bridge handles ECS lifecycle tombstone draining, partition-group activation
///        gating, proxy handle tracking, and LWC origin-rebase shifting with ZERO hard-coded
///        ECS components.
#pragma once

#include <ECS/IECS.h>
#include <SpatialAccel/ISpatialAccel.h>

#include <cstdint>
#include <unordered_map>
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
template <CComponent TBoundsComp>
class TSpatialSyncBridge
{
public:
    void Bind(IECSRegistry& InRegistry, ISpatialIndex& InIndex)
    {
        Registry        = &InRegistry;
        Index           = &InIndex;
        LifecycleCursor = InRegistry.GetLifecycleEventSequence();
        EntityToProxy.clear();
    }

    void Unbind()
    {
        if (Index != nullptr)
        {
            Index->Clear();
        }
        EntityToProxy.clear();
        Registry = nullptr;
        Index    = nullptr;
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
    template <typename TExtractAabbFn, typename TExtractLayerFn>
    void SyncFromRegistry(TExtractAabbFn&& ExtractAabb, TExtractLayerFn&& ExtractLayerBits)
    {
        if (Registry == nullptr || Index == nullptr) { return; }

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

        // 3. Insert / update all active entities carrying TBoundsComp.
        const IECSRegistry& ConstReg = *Registry;
        ConstReg.Query().ForEach([&](FEntity Entity, const TBoundsComp& Bounds)
        {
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

    template <typename TExtractAabbFn>
    void SyncFromRegistry(TExtractAabbFn&& ExtractAabb)
    {
        SyncFromRegistry(
            std::forward<TExtractAabbFn>(ExtractAabb),
            [](const IECSRegistry&, FEntity, const TBoundsComp&) noexcept -> std::uint64_t { return 1ull; });
    }

    void ClearTracking()
    {
        if (Index != nullptr) { Index->Clear(); }
        EntityToProxy.clear();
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
            std::forward<TExtractLayerFn>(ExtractLayerBits));
    }

    template <typename TExtractAabbFn>
    void FullResync(TExtractAabbFn&& ExtractAabb)
    {
        ClearTracking();
        SyncFromRegistry(std::forward<TExtractAabbFn>(ExtractAabb));
    }

    [[nodiscard]] FSpatialProxyHandle FindProxy(FEntity Entity) const noexcept
    {
        const auto It = EntityToProxy.find(Entity);
        return (It != EntityToProxy.end()) ? It->second : KInvalidSpatialProxy;
    }

    [[nodiscard]] std::size_t GetTrackedProxyCount() const noexcept { return EntityToProxy.size(); }

private:
    IECSRegistry*  Registry        = nullptr;
    ISpatialIndex* Index           = nullptr;
    std::uint64_t  LifecycleCursor = 0;
    std::unordered_map<FEntity, FSpatialProxyHandle, FEntityHasher> EntityToProxy;
};

} // namespace Maho
