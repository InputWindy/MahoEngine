// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "DataLayerEvaluator.h"
#include "SpatialHash.h"

#include <cstdint>
#include <map>
#include <span>
#include <unordered_set>
#include <vector>

namespace Maho::WorldPartitionDetail
{

struct FCellRuntime
{
    ECellStateType StateType        = ECellStateType::Unloaded;
    std::uint64_t  LoadGeneration   = 0;
    std::int32_t   Priority         = 0;
    bool           bHlodProxy       = false;
    FCellKey       ProxyCellKey{};
};

struct FStreamingPlan
{
    std::vector<FCellKey> ToDeactivate;     ///< Normal & HLOD cells transitioning Activated -> Loaded (before unload!)
    std::vector<FCellKey> ToUnload;         ///< Cells transitioning Loaded/Loading -> Unloaded
    std::vector<FCellKey> ToLoad;           ///< Cells transitioning Unloaded -> Loading
    std::vector<FCellKey> ToActivate;       ///< Normal cells transitioning Loaded -> Activated
    std::vector<FCellKey> ToActivateHlod;   ///< HLOD proxies transitioning Loaded -> Activated
    std::vector<FCellKey> ToDeactivateHlod; ///< HLOD proxies hidden because source cells became Activated
    std::uint32_t         HysteresisRetained = 0;
    std::uint32_t         PendingCount       = 0;
};

class CStreamingStateMachine
{
public:
    void Reset();
    void ClearCells();

    void RegisterCell(const FCellDescriptor& Desc);
    void UnregisterCell(const FCellKey& Key);

    [[nodiscard]] ECellStateType GetState(const FCellKey& Key) const noexcept;
    [[nodiscard]] std::uint64_t GetLoadGeneration(const FCellKey& Key) const noexcept;
    std::uint64_t BeginLoad(const FCellKey& Key);
    void SetState(const FCellKey& Key, ECellStateType State);

    // Key order is stable even during non-allocating teardown. Unload only
    // changes runtime values and the separate set of resident cells.
    template <typename F>
    void ForEachResident(F&& Visit) const noexcept
    {
        if (NonUnloadedCells.empty()) { return; }
        for (const auto& [Key, Runtime] : Runtimes)
        {
            if (Runtime.StateType != ECellStateType::Unloaded) { Visit(Key); }
        }
    }

    bool NotifyLoaded(const FCellKey& Key, std::uint64_t LoadGen);
    bool NotifyLoadFailed(const FCellKey& Key, std::uint64_t LoadGen);

    /// @brief Plans one frame of streaming transitions using `CSpatialHash` candidate gathering
    ///        (never linearly scans every unloaded cell in a 200 km world!).
    FStreamingPlan Plan(const CSpatialHash& Hash,
        const CDataLayerEvaluator& DataLayers,
        std::span<const FStreamingSourceDesc> Sources,
        std::uint32_t MaxLoadsPerFrame,
        std::uint32_t MaxActivationsPerFrame,
        std::uint32_t MaxUnloadsPerFrame) const;

    [[nodiscard]] bool HasActivatedSourceChild(const FCellKey& ProxyKey, const CSpatialHash& Hash) const noexcept;
    [[nodiscard]] bool AllSourceChildrenActivated(const FCellKey& ProxyKey, const CSpatialHash& Hash) const noexcept;

    void AccumulateStateCounts(FWorldPartitionStats& Stats) const noexcept;
    void EnumerateCells(const CSpatialHash& Hash, std::vector<FCellInspectInfo>& OutCells,
        bool bNonUnloadedOnly) const;

private:
    struct FSourceEval
    {
        bool   bInLoadRange    = false;
        bool   bInUnloadBand   = false;
        bool   bWantsActivate  = false;
        double NearestDistSq   = 1e300;
    };

    [[nodiscard]] FSourceEval EvaluateCellAgainstSources(const FCellDescriptor& Desc,
        const FGridDesc& Grid,
        std::span<const FStreamingSourceDesc> Sources) const noexcept;

    std::map<FCellKey, FCellRuntime>        Runtimes;
    std::unordered_set<FCellKey, FCellKeyHasher> NonUnloadedCells; ///< Cells currently Loading/Loaded/Activated
    std::vector<FCellKey>                   AlwaysOrNonSpatialCells;
    std::map<FCellKey, std::vector<FCellKey>> ProxyToChildren;
    std::uint64_t                           NextLoadGen = 1;
};

} // namespace Maho::WorldPartitionDetail
