// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Pure-mechanism WorldPartition contract (`WorldPartition` logical module):
///        multi-instance session factory (`IWorldPartitionFactory`), per-world partition session
///        (`IWorldPartitionSession`), and cell lifecycle sink (`ICellActivationSink`).
///
/// Service access uses `TServiceLease<IWorldPartitionFactory>` (R1-10).
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

class ICellActivationSink
{
public:
    virtual ~ICellActivationSink() = default;

    virtual bool OnCellLoadRequested(const FCellKey& Key, const FCellDescriptor& Desc) = 0;
    virtual bool OnCellActivateRequested(const FCellKey& Key, const FCellDescriptor& Desc) = 0;
    virtual void OnCellDeactivateRequested(const FCellKey& Key) = 0;
    virtual void OnCellUnloadRequested(const FCellKey& Key) = 0;
};

/// @brief One independent world partition state machine (main world, dungeon, editor, preview, test).
///
/// Single-threaded game-thread frame-boundary contract per session instance.
class IWorldPartitionSession
{
public:
    virtual ~IWorldPartitionSession() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

    virtual void Reset() = 0;
    virtual void ConfigureLwc(ELwcPolicyType Policy, ERebaseAxisMaskType RebaseAxes,
        double TileSize, double RebaseThreshold, double SnapCellSize = 256.0) = 0;

    // ── Grids ─────────────────────────────────────────────────────────────────────────────────

    virtual bool RegisterGrid(const FGridDesc& Desc) = 0;
    [[nodiscard]] virtual std::span<const FGridDesc> GetGrids() const noexcept = 0;

    // ── Cells ─────────────────────────────────────────────────────────────────────────────────

    virtual bool RegisterCell(const FCellDescriptor& Desc) = 0;
    virtual bool UnregisterCell(const FCellKey& Key) = 0;
    virtual void ClearCells() = 0;
    [[nodiscard]] virtual std::uint32_t GetCellCount() const noexcept = 0;
    [[nodiscard]] virtual const FCellDescriptor* FindCell(const FCellKey& Key) const noexcept = 0;

    // ── Data Layers ───────────────────────────────────────────────────────────────────────────

    virtual bool RegisterDataLayer(const FDataLayerDesc& Desc) = 0;
    virtual bool SetDataLayerState(std::string_view LayerName, EDataLayerStateType StateType) = 0;
    [[nodiscard]] virtual EDataLayerStateType GetEffectiveDataLayerState(std::string_view LayerName) const = 0;
    [[nodiscard]] virtual std::uint32_t GetDataLayerEpoch() const noexcept = 0;

    // ── Streaming ─────────────────────────────────────────────────────────────────────────────

    virtual void SetStreamingSources(std::span<const FStreamingSourceDesc> Sources) = 0;
    virtual void SetActivationSink(ICellActivationSink* Sink) = 0;
    virtual std::size_t UpdateStreaming(std::uint32_t MaxLoadsPerFrame,
        std::uint32_t MaxActivationsPerFrame, std::uint32_t MaxUnloadsPerFrame) = 0;
    virtual bool NotifyCellLoaded(const FCellKey& Key) = 0;
    [[nodiscard]] virtual ECellStateType GetCellState(const FCellKey& Key) const = 0;

    // ── Spatial queries ───────────────────────────────────────────────────────────────────────

    virtual void QueryIntersectingCells(const FBox3d& Region, std::vector<FCellKey>& OutCells) const = 0;
    virtual void QueryCellsAt(const FVec3d& Position, std::vector<FCellKey>& OutCells) const = 0;

    // ── LWC Origin tracking & rebase cursor ring ──────────────────────────────────────────────

    virtual void UpdateWorldOrigin(const FVec3d& FocusWorldPos) = 0;
    [[nodiscard]] virtual FWorldOriginState GetWorldOriginState() const = 0;
    [[nodiscard]] virtual FVec3 ToRelative(const FVec3d& Absolute) const = 0;
    [[nodiscard]] virtual FVec3d ToAbsolute(const FVec3& Relative) const = 0;

    [[nodiscard]] virtual std::size_t ReadOriginRebaseEvents(std::uint64_t& InOutCursor,
        std::vector<FWorldOriginRebaseEvent>& OutEvents) const = 0;
    [[nodiscard]] virtual std::uint64_t GetOriginRebaseEventSequence() const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t GetOriginRebaseEventCount() const noexcept = 0;

    // ── HLOD layers ───────────────────────────────────────────────────────────────────────────

    virtual bool RegisterHlodLayer(const FHlodLayerDesc& Desc) = 0;
    [[nodiscard]] virtual std::span<const FHlodLayerDesc> GetHlodLayers() const noexcept = 0;
    [[nodiscard]] virtual std::int32_t FindHlodLayer(std::string_view LayerName) const = 0;
    [[nodiscard]] virtual FCellKey ComputeHlodProxyCellKey(const FCellKey& SourceKey,
        std::int32_t HlodLayerIndex) const = 0;
    [[nodiscard]] virtual std::uint32_t GetHlodProxyCellCount() const noexcept = 0;
    [[nodiscard]] virtual bool IsHlodProxyCell(const FCellKey& Key) const = 0;
    [[nodiscard]] virtual bool IsHlodProxyActive(const FCellKey& Key) const = 0;

    // ── LevelInstance / PackedLevelActor ──────────────────────────────────────────────────────

    virtual bool RegisterLevelInstance(const FLevelInstanceDesc& Desc) = 0;
    [[nodiscard]] virtual std::uint32_t GetLevelInstanceCount() const noexcept = 0;
    [[nodiscard]] virtual std::span<const FPackedInstanceCluster> GetLevelInstanceClusters(
        const FEntityGuid& InstanceGuid) const = 0;
    [[nodiscard]] virtual FLevelInstancePackStats GetLevelInstanceStats() const noexcept = 0;
    [[nodiscard]] virtual FCellKey GetLevelInstanceCellKey(const FEntityGuid& InstanceGuid) const = 0;

    // ── Stats ─────────────────────────────────────────────────────────────────────────────────

    [[nodiscard]] virtual FWorldPartitionStats GetStats() const = 0;
};

/// @brief Multi-instance factory for world partition sessions (logical module `"WorldPartition"`).
class IWorldPartitionFactory
{
public:
    virtual ~IWorldPartitionFactory() = default;

    [[nodiscard]] virtual IWorldPartitionSession* CreateSession(std::string_view Name = {}) = 0;
    virtual bool DestroySession(IWorldPartitionSession* Session) = 0;
    [[nodiscard]] virtual std::size_t GetSessionCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IWorldPartitionFactory> GetWorldPartitionFactory(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IWorldPartitionFactory>();
}

} // namespace Maho
