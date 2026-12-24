// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Optional ECS <-> SpatialAccel synchronization bridge used by `FGameplayFramework`
///        whenever a specialization enables both `Scene` and `SpatialAccel`.
///        Consumes ECS lifecycle tombstones automatically so destroyed entities / unloaded chunk
///        groups never leave stale proxies in `ISpatialIndex`.
#pragma once

#include <ECS/IECS.h>
#include <Scene/IScene.h>
#include <SpatialAccel/ISpatialAccel.h>

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace Maho
{

/// @brief Optional ECS component attaching a spatial layer bitmask to a scene entity.
struct FSpatialLayerComponent
{
    std::uint64_t LayerBits = 1ull;
};

static_assert(std::is_trivially_copyable_v<FSpatialLayerComponent>,
    "FSpatialLayerComponent must stay trivially copyable");

/// @brief Header-only bridge keeping an `ISpatialIndex` in sync with `IECSRegistry` + `FSceneBoundsComponent`.
class FSceneSpatialBridge
{
public:
    void Bind(IECSRegistry& InRegistry, ISpatialIndex& InIndex)
    {
        Registry        = &InRegistry;
        Index           = &InIndex;
        LifecycleCursor = InRegistry.GetLifecycleEventSequence();
        EntityToProxy.clear();
        (void)Registry->RegisterComponent<FSpatialLayerComponent>();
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

    /// @brief Applies origin rebase events to the spatial index (full resync on ring overflow).
    void ApplyOriginRebase(const FVec3d& TotalDelta, bool bRingOverflowed)
    {
        if (Index == nullptr) { return; }
        if (bRingOverflowed || !Index->ShiftOrigin(TotalDelta))
        {
            FullResync();
        }
    }

    /// @brief Reclaims proxies for destroyed entities / removed bounds, and inserts/updates active ones.
    void SyncFromRegistry()
    {
        if (Registry == nullptr || Index == nullptr) { return; }

        // 1. Drain ECS tombstones for deleted entities or removed FSceneBoundsComponent.
        std::vector<FEcsLifecycleEvent> Events;
        bool bOverflowed = false;
        (void)Registry->ReadComponentRemovals<FSceneBoundsComponent>(LifecycleCursor, Events, &bOverflowed);

        if (bOverflowed)
        {
            for (auto It = EntityToProxy.begin(); It != EntityToProxy.end(); )
            {
                if (!Registry->IsAlive(It->first) || !Registry->HasComponent<FSceneBoundsComponent>(It->first))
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

        // 3. Insert / update all active entities carrying FSceneBoundsComponent.
        const IECSRegistry& ConstReg = *Registry;
        ConstReg.Query().ForEach([&](FEntity Entity, const FSceneBoundsComponent& Bounds)
        {
            if (!Bounds.RelativeWorldAabb.IsValid()) { return; }
            std::uint64_t LayerBits = 1ull;
            if (const auto* LayerComp = ConstReg.GetComponentConst<FSpatialLayerComponent>(Entity))
            {
                LayerBits = LayerComp->LayerBits;
            }

            auto It = EntityToProxy.find(Entity);
            if (It == EntityToProxy.end())
            {
                const FSpatialProxyHandle Handle = Index->Insert(Bounds.RelativeWorldAabb, Entity.Pack(), LayerBits);
                if (Handle.IsValid())
                {
                    EntityToProxy.emplace(Entity, Handle);
                }
            }
            else
            {
                (void)Index->SetLayerBits(It->second, LayerBits);
                (void)Index->Update(It->second, Bounds.RelativeWorldAabb);
            }
        });
    }

    void FullResync()
    {
        if (Index != nullptr) { Index->Clear(); }
        EntityToProxy.clear();
        if (Registry != nullptr)
        {
            LifecycleCursor = Registry->GetLifecycleEventSequence();
        }
        SyncFromRegistry();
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
