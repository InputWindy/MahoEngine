// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>
#include "DataLayerEvaluator.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

namespace Maho::WorldPartitionDetail
{

struct FCellRuntime
{
    FCellDescriptor Desc;
    ECellStateType  StateType  = ECellStateType::Unloaded;
    double          Distance   = 0.0;
    bool            bHasSource = false;
};

struct FStreamingPlan
{
    std::vector<FCellKey> ToLoad;
    std::vector<FCellKey> ToActivate;
    std::vector<FCellKey> ToDeactivate;
    std::vector<FCellKey> ToUnload;
    std::vector<FCellKey> ToDeactivateHlod;
    std::vector<FCellKey> ToActivateHlod;

    std::uint32_t HysteresisRetainedCount = 0;
    std::uint32_t PendingCount            = 0;

    [[nodiscard]] std::size_t TotalCount() const noexcept
    {
        return ToLoad.size() + ToActivate.size() + ToDeactivate.size() + ToUnload.size()
            + ToDeactivateHlod.size() + ToActivateHlod.size();
    }

    void Clear()
    {
        ToLoad.clear();
        ToActivate.clear();
        ToDeactivate.clear();
        ToUnload.clear();
        ToDeactivateHlod.clear();
        ToActivateHlod.clear();
        HysteresisRetainedCount = 0;
        PendingCount            = 0;
    }
};

class CStreamingStateMachine
{
public:
    void Reset();
    [[nodiscard]] bool Register(const FCellDescriptor& Desc);
    [[nodiscard]] bool Unregister(const FCellKey& Key);
    [[nodiscard]] bool Contains(const FCellKey& Key) const;
    [[nodiscard]] const FCellDescriptor* Find(const FCellKey& Key) const;
    [[nodiscard]] ECellStateType GetState(const FCellKey& Key) const;
    [[nodiscard]] bool SetState(const FCellKey& Key, ECellStateType StateType);
    [[nodiscard]] bool NotifyLoaded(const FCellKey& Key);

    [[nodiscard]] std::size_t GetCellCount() const noexcept { return Cells.size(); }
    [[nodiscard]] const std::map<FCellKey, FCellRuntime>& GetCells() const noexcept { return Cells; }

    [[nodiscard]] bool IsHlodProxy(const FCellKey& Key) const;
    [[nodiscard]] std::size_t GetHlodProxyCount() const noexcept;
    [[nodiscard]] const std::vector<FCellKey>* FindProxiedCells(const FCellKey& ProxyKey) const;
    [[nodiscard]] bool MergeDataLayerMask(const FCellKey& Key, std::uint64_t Mask);
    [[nodiscard]] bool HasVisibleDescendant(const FCellKey& ProxyKey) const;

    void Clear();

    void Plan(const std::vector<FGridDesc>& Grids, std::span<const FStreamingSourceDesc> Sources,
        const CDataLayerEvaluator& Layers, std::span<const FHlodLayerDesc> HlodLayers,
        std::uint32_t MaxLoads, std::uint32_t MaxActivations, std::uint32_t MaxUnloads,
        double HysteresisRatio, FStreamingPlan& Out) const;

private:
    struct FActionCandidate
    {
        FCellKey     Key{};
        double       Distance = 0.0;
        std::int32_t Priority = 0;
    };

    void DetachFromProxyIndex(const FCellDescriptor& Desc);
    void AttachToProxyIndex(const FCellDescriptor& Desc);

    std::map<FCellKey, FCellRuntime>          Cells;
    std::map<FCellKey, std::vector<FCellKey>> ProxiedCells;
};

} // namespace Maho::WorldPartitionDetail
