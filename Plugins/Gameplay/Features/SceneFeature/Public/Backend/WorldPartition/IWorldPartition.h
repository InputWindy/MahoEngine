// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Pure-mechanism WorldPartition contract (`WorldPartition` logical module):
///        multi-instance session factory (`IWorldPartitionFactory`), per-world streaming session
///        (`IWorldPartitionSession`), and cell lifecycle sink (`ICellActivationSink`).
///
/// v2 Cleanliness & Bug Fixes:
///   - Zero ECS/Scene/SpatialAccel/RHI coupling; world-origin tracking belongs to the optional scene feature.
///   - Multi-user authoring leases moved to independent `SpatialLease` plugin.
///   - Load-generation tokens (`std::uint64_t LoadGen`) + `NotifyCellLoadFailed` prevent stuck `Loading`
///     cells and stale async completions after cancel/reload.
///   - Synchronous `NotifyCellLoaded` inside `OnCellLoadRequested` is explicitly supported.
///   - Thread safety: `IWorldPartitionFactory` is thread-safe; each `IWorldPartitionSession` is
///     single-threaded game-thread frame-boundary only.
///   - During `RequestStop`, `CreateSession` returns `nullptr` while existing sessions remain valid
///     until callers release their `TServiceLease<IWorldPartitionFactory>`.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Maho
{

class ICellActivationSink
{
public:
    virtual ~ICellActivationSink() = default;

    /// Check before allocating a load generation. Backpressure leaves unissued
    /// candidates pending, allowing activation and unload work to proceed.
    [[nodiscard]] virtual bool CanRequestLoad() const noexcept { return true; }

    /// @brief Requests asynchronous (or synchronous) loading of `Key` with monotonic `LoadGen`.
    ///        Implementations pass `LoadGen` back to `NotifyCellLoaded` or `NotifyCellLoadFailed`.
    virtual bool OnCellLoadRequested(const FCellKey& Key, const FCellDescriptor& Desc, std::uint64_t LoadGen) = 0;

    /// @brief Requests activation of a `Loaded` cell. Return false to refuse (triggers HLOD rollback).
    virtual bool OnCellActivateRequested(const FCellKey& Key, const FCellDescriptor& Desc) = 0;

    virtual void OnCellDeactivateRequested(const FCellKey& Key) = 0;
    virtual void OnCellUnloadRequested(const FCellKey& Key) = 0;

    /// Final notification after all unloads, including on Reset and session destruction.
    /// Release references to the session. No further calls until explicitly reattached.
    virtual void OnActivationSinkDetached() noexcept {}
};

class IWorldPartitionSession
{
public:
    virtual ~IWorldPartitionSession() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

    /// @brief Deactivates/unloads active cells through the sink, clears sink, and resets all state.
    virtual void Reset() = 0;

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
    /// Driver-only between updates. Keep the sink alive until detached. Replacing
    /// the sink (including first attachment after sinkless updates) invalidates all
    /// loads and returns cells to Unloaded without losing descriptors or sources.
    /// Reinstalling the same pointer is a no-op. Callbacks must not mutate or
    /// destroy the session except for completing the load being requested.
    virtual void SetActivationSink(ICellActivationSink* Sink) noexcept = 0;

    virtual std::size_t UpdateStreaming(std::uint32_t MaxLoadsPerFrame,
        std::uint32_t MaxActivationsPerFrame, std::uint32_t MaxUnloadsPerFrame) = 0;

    /// Complete only the request issued by this session. Keep the nonzero
    /// generation supplied to the loader, never substitute a later lookup.
    virtual bool NotifyCellLoaded(const FCellKey& Key, std::uint64_t LoadGen) = 0;

    /// @brief Fails a pending load, returning the cell cleanly to `Unloaded` so it never hangs in `Loading`.
    virtual bool NotifyCellLoadFailed(const FCellKey& Key, std::uint64_t LoadGen) = 0;

    [[nodiscard]] virtual ECellStateType GetCellState(const FCellKey& Key) const = 0;
    [[nodiscard]] virtual std::uint64_t GetCellLoadGeneration(const FCellKey& Key) const noexcept = 0;

    // ── Spatial queries (strictly over registered cells) ──────────────────────────────────────

    virtual void QueryIntersectingCells(const FBox3d& Region, std::vector<FCellKey>& OutCells) const = 0;
    virtual void QueryCellsAt(const FVec3d& Position, std::vector<FCellKey>& OutCells) const = 0;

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
    [[nodiscard]] virtual bool TryGetLevelInstanceCellKey(const FEntityGuid& InstanceGuid,
        FCellKey& OutKey) const noexcept = 0;

    // ── Stats & read-only introspection ───────────────────────────────────────────────────────

    [[nodiscard]] virtual FWorldPartitionStats GetStats() const = 0;
    virtual void EnumerateDataLayers(std::vector<FDataLayerInspectInfo>& OutLayers) const = 0;
    /// @brief Enumerates cells for introspection. Set `bNonUnloadedOnly = true` to inspect only
    ///        active / loaded / loading cells (avoids dumping massive unloaded grids).
    virtual void EnumerateCells(std::vector<FCellInspectInfo>& OutCells, bool bNonUnloadedOnly = false) const = 0;
    [[nodiscard]] virtual std::span<const FStreamingSourceDesc> GetStreamingSources() const noexcept = 0;
};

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
