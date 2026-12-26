// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Component-agnostic WorldPartition <-> ECS asynchronous streaming orchestrator.
///        Owned by the scene feature when partition streaming is enabled.
///        Handles dedicated `FThreadedServer` async cell loading, `TMailbox` completion marshalling,
///        `LoadGeneration` stale-load rejection, exception-safe failure recovery, and per-cell
///        ECS `FChunkGroupId` activation/deactivation/destruction — while delegating concrete
///        entity/component materialization & delta persistence to project-supplied callbacks.
///        ZERO hard-coded ECS components and ZERO `IScene` dependency.
#pragma once

#include <Core/Diagnostics/Fatal.h>
#include <ECS/IECS.h>
#include <Runtime/Async/AsyncHost.h>
#include <Runtime/Async/EventChannel.h>
#include <Runtime/Async/ThreadedServer.h>
#include <Runtime/Async/UniqueFunction.h>
#include <WorldPartition/IWorldPartition.h>

#include <algorithm>
#include <any>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <vector>

namespace Maho
{

/// @brief Opaque per-cell load payload carried from the async loader thread back to the main thread.
///        Projects store whatever decoded cell representation they want inside `UserData` (and may
///        also populate engine-neutral `PackedClusters`).
struct FCellLoadedPayload
{
    FCellKey                            Key{};
    std::any                            UserData;
    std::vector<FPackedInstanceCluster> PackedClusters;
};

/// @brief Runs on the dedicated `GameplayCellLoader` background thread (or synchronously if no
///        `IAsyncRuntime` is installed). Must NOT mutate `IECSRegistry` directly.
using FCellAsyncLoadFn = TUniqueFunction<bool(const FCellKey& Key, const FCellDescriptor& Desc,
    FCellLoadedPayload& OutPayload)>;

/// @brief Runs on the main thread when a cell finishes loading, receiving its dedicated `FChunkGroupId`
///        so the project can spawn whatever ECS entities/components belong to that cell.
using FCellMaterializeFn = TUniqueFunction<void(const FCellKey& Key, FChunkGroupId GroupId,
    IECSRegistry& Registry, const FCellLoadedPayload& Payload)>;

/// @brief Runs on the main thread right before the cell's ECS chunk group is bulk-destroyed on unload,
///        allowing the project to save any dirty entity deltas or reconcile project-side indexes.
using FCellBeforeUnloadFn = TUniqueFunction<void(const FCellKey& Key, FChunkGroupId GroupId,
    IECSRegistry& Registry)>;

/// @brief Runs on the main thread right after `Registry.DestroyPartitionGroup(GroupId)` completes,
///        allowing project-side scene/spatial indexes to reconcile deleted entities immediately.
using FCellAfterUnloadFn = TUniqueFunction<void(const FCellKey& Key, FChunkGroupId GroupId,
    IECSRegistry& Registry)>;

/// @brief Header-only async streaming bridge connecting `IWorldPartitionSession` to `IECSRegistry`.
///        Uses `Runtime/Async` (`FThreadedServer` + `TMailbox`) with exception-safe stop & LoadGeneration tracking.
///        The driver serializes calls, including changes to callbacks. Each accepted load retains
///        its own loader until completion. The loader may run and release captures on its server.
///        Materialized cells own their groups until unload or shutdown. Keep other entities in
///        separate groups and keep callback targets alive until Shutdown returns.
class FPartitionStreamingBridge final : public ICellActivationSink
{
public:
    FPartitionStreamingBridge()
        : LoaderServer("GameplayCellLoader", Detail::AsyncModuleName)
        , CompletedLoads(Detail::AsyncModuleName)
    {
    }

    ~FPartitionStreamingBridge() override
    {
        Shutdown();
    }

    FPartitionStreamingBridge(const FPartitionStreamingBridge&) = delete;
    FPartitionStreamingBridge& operator=(const FPartitionStreamingBridge&) = delete;

    bool Initialize(IECSRegistry& InRegistry, IWorldPartitionSession& InPartition, bool bEnableAsyncServer)
    {
        if (Registry || Partition) { return false; }
        Registry  = &InRegistry;
        Partition = &InPartition;
        bFailed.store(false, std::memory_order_release);
        bStopping.store(false, std::memory_order_release);

        Partition->SetActivationSink(this);

        if (bEnableAsyncServer)
        {
            bHasAsyncServer = LoaderServer.Initialize();
            if (!bHasAsyncServer) { Shutdown(); return false; }
        }
        return true;
    }

    void BeginStop() noexcept
    {
        bStopping.store(true, std::memory_order_release);
    }

    [[nodiscard]] bool IsStopReady() const noexcept
    {
        return InFlightLoads.load(std::memory_order_acquire) == 0;
    }

    void Shutdown() noexcept
    {
        BeginStop();
        if (bHasAsyncServer)
        {
            // The server must have joined before destroying captures that reference this bridge.
            LoaderServer.Shutdown();
            bHasAsyncServer = false;
        }
        if (Partition)
        {
            try { Partition->SetActivationSink(nullptr); }
            catch (...) { ReportError("WorldPartition failed to disconnect its activation sink"); }
        }
        CompletedLoads.Clear();
        while (!CellBindings.empty())
        {
            const auto Key = CellBindings.begin()->first;
            OnCellUnloadRequested(Key);
        }
        CellLoader.reset();
        CellMaterializer  = {};
        CellBeforeUnload  = {};
        CellAfterUnload   = {};
        Partition = nullptr;
        Registry  = nullptr;
    }

    void SetCellLoader(FCellAsyncLoadFn Loader)
    {
        CellLoader = Loader ? std::make_shared<FCellAsyncLoadFn>(std::move(Loader)) : nullptr;
    }

    void SetCellMaterializer(FCellMaterializeFn Materializer)
    {
        CellMaterializer = std::move(Materializer);
    }

    void SetCellBeforeUnloadCallback(FCellBeforeUnloadFn Callback)
    {
        CellBeforeUnload = std::move(Callback);
    }

    void SetCellAfterUnloadCallback(FCellAfterUnloadFn Callback)
    {
        CellAfterUnload = std::move(Callback);
    }

    /// @brief Drains completed async loads deterministically and notifies `IWorldPartitionSession`
    ///        with the exact `LoadGen` token (calls `NotifyCellLoadFailed` on failures so cells never hang).
    std::size_t PumpAsyncCellLoads()
    {
        if (Registry == nullptr || Partition == nullptr) { return 0; }
        if (bFailed.load(std::memory_order_acquire)) { throw std::runtime_error("Cell streaming failed"); }

        std::vector<FCompletedLoad> Batch;
        CompletedLoads.Drain(Batch);
        if (Batch.empty()) { return 0; }

        std::sort(Batch.begin(), Batch.end(),
            [](const FCompletedLoad& A, const FCompletedLoad& B) noexcept
            {
                return (A.Key != B.Key) ? (A.Key < B.Key) : (A.LoadGen < B.LoadGen);
            });

        std::size_t Processed = 0;
        for (const FCompletedLoad& Item : Batch)
        {
            if (Partition->GetCellLoadGeneration(Item.Key) != Item.LoadGen
                || Partition->GetCellState(Item.Key) != ECellStateType::Loading)
            {
                continue; // Stale completion from a cancelled/superseded load.
            }

            if (!Item.bSucceeded)
            {
                (void)Partition->NotifyCellLoadFailed(Item.Key, Item.LoadGen);
                continue;
            }

            try
            {
                MaterializeCellPayload(Item.Key, Item.Payload);
            }
            catch (...)
            {
                OnCellUnloadRequested(Item.Key);
                (void)Partition->NotifyCellLoadFailed(Item.Key, Item.LoadGen);
                throw;
            }
            if (!Partition->NotifyCellLoaded(Item.Key, Item.LoadGen))
            {
                OnCellUnloadRequested(Item.Key);
                continue;
            }
            ++Processed;
        }
        return Processed;
    }

    void FlushAsyncCellLoads()
    {
        if (bHasAsyncServer)
        {
            LoaderServer.Flush();
        }
        (void)PumpAsyncCellLoads();
    }

    /// @brief Promotes an entity out of its cell chunk group into `KGlobalChunkGroup` so it survives cell unloads.
    bool PromoteToGlobalGroup(FEntity Entity)
    {
        if (Registry == nullptr || !Registry->IsAlive(Entity)) { return false; }
        return Registry->SetEntityPartitionGroup(Entity, KGlobalChunkGroup);
    }

    [[nodiscard]] FChunkGroupId FindCellChunkGroup(const FCellKey& Key) const noexcept
    {
        const auto It = CellBindings.find(Key);
        return (It != CellBindings.end()) ? It->second.GroupId : KGlobalChunkGroup;
    }

    [[nodiscard]] std::size_t GetPendingAsyncLoadCount() const noexcept
    {
        return InFlightLoads.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::span<const FPackedInstanceCluster> GetActiveCellClusters(const FCellKey& Key) const noexcept
    {
        const auto It = CellBindings.find(Key);
        if (It == CellBindings.end() || !It->second.bActive) { return {}; }
        return It->second.Clusters;
    }

    // ── ICellActivationSink ───────────────────────────────────────────────────────────────────

    bool OnCellLoadRequested(const FCellKey& Key, const FCellDescriptor& CellDesc, std::uint64_t LoadGen) override
    {
        if (!Registry || bStopping.load(std::memory_order_acquire)) { return false; }
        // Take a snapshot on the driver. Never block later requests on a running loader.
        auto Load = [this, Key, CellDesc, LoadGen, Loader = CellLoader]() mutable
        {
            auto Callback = std::move(Loader);
            FCompletedLoad Done{};
            Done.Key         = Key;
            Done.LoadGen     = LoadGen;
            Done.Payload.Key = Key;
            try
            {
                Done.bSucceeded = !bStopping.load(std::memory_order_acquire)
                    && (!Callback || (*Callback)(Key, CellDesc, Done.Payload));
            }
            catch (...) { Done.bSucceeded = false; }
            try { CompletedLoads.Push(std::move(Done)); }
            catch (...) { bFailed.store(true, std::memory_order_release); }
        };

        if (!bHasAsyncServer || !CellLoader)
        {
            Load();
            return !bFailed.load(std::memory_order_acquire);
        }

        InFlightLoads.fetch_add(1, std::memory_order_acq_rel);
        try
        {
            if (LoaderServer.TryPost([this, Load = std::move(Load)]() mutable
            {
                Load();
                InFlightLoads.fetch_sub(1, std::memory_order_acq_rel);
            })) { return true; }
        }
        catch (...) { ReportError("WorldPartition failed to post a cell load"); }
        InFlightLoads.fetch_sub(1, std::memory_order_acq_rel);
        return false;
    }

    bool OnCellActivateRequested(const FCellKey& Key, const FCellDescriptor&) override
    {
        if (Registry == nullptr) { return false; }
        auto It = CellBindings.find(Key);
        if (It == CellBindings.end() || bStopping.load(std::memory_order_acquire)) { return false; }
        Registry->SetPartitionGroupActive(It->second.GroupId, true);
        It->second.bActive = true;
        return true;
    }

    void OnCellDeactivateRequested(const FCellKey& Key) override
    {
        if (Registry == nullptr) { return; }
        auto It = CellBindings.find(Key);
        if (It == CellBindings.end()) { return; }
        Registry->SetPartitionGroupActive(It->second.GroupId, false);
        It->second.bActive = false;
    }

    void OnCellUnloadRequested(const FCellKey& Key) override
    {
        if (Registry == nullptr) { return; }
        auto Binding = CellBindings.extract(Key);
        if (Binding.empty()) { return; }
        const auto Group = Binding.mapped().GroupId;
        // One failing callback must not strand this group or suppress later unloads.
        try
        {
            if (CellBeforeUnload) { CellBeforeUnload(Key, Group, *Registry); }
        }
        catch (...)
        {
            bFailed.store(true, std::memory_order_release);
            ReportError("WorldPartition before-unload callback failed");
        }
        try
        {
            (void)Registry->DestroyPartitionGroup(Group);
            if (CellAfterUnload) { CellAfterUnload(Key, Group, *Registry); }
        }
        catch (...)
        {
            bFailed.store(true, std::memory_order_release);
            ReportError("WorldPartition group cleanup failed");
        }
    }

private:
    struct FCompletedLoad
    {
        FCellKey           Key{};
        std::uint64_t      LoadGen    = 0;
        FCellLoadedPayload Payload;
        bool               bSucceeded = false;
    };

    struct FCellBinding
    {
        FChunkGroupId                       GroupId       = KGlobalChunkGroup;
        bool                                bActive       = false;
        std::vector<FPackedInstanceCluster> Clusters;
    };

    void MaterializeCellPayload(const FCellKey& Key, const FCellLoadedPayload& Payload)
    {
        // Allocate only at materialization. Pending or cancelled loads never own ECS groups.
        OnCellUnloadRequested(Key);
        while (NextGroupId != KGlobalChunkGroup
            && (!Registry->IsPartitionGroupActive(NextGroupId)
                || Registry->GetPartitionGroupEntityCount(NextGroupId) != 0))
        {
            ++NextGroupId;
        }
        if (NextGroupId == KGlobalChunkGroup) { throw std::overflow_error("No free cell group"); }
        const FChunkGroupId GroupId = NextGroupId++;
        FCellBinding& Binding = CellBindings[Key];
        Binding.GroupId = GroupId;
        Registry->SetPartitionGroupActive(GroupId, false);
        Binding.Clusters      = Payload.PackedClusters;

        if (CellMaterializer)
        {
            CellMaterializer(Key, GroupId, *Registry, Payload);
        }
    }

    IECSRegistry*           Registry  = nullptr;
    IWorldPartitionSession* Partition = nullptr;

    std::atomic<bool>        bStopping{ false };
    std::atomic<bool>        bFailed{ false };
    std::atomic<std::size_t> InFlightLoads{ 0 };
    bool                     bHasAsyncServer = false;
    FThreadedServer          LoaderServer;
    TMailbox<FCompletedLoad> CompletedLoads;
    std::shared_ptr<FCellAsyncLoadFn> CellLoader;

    FCellMaterializeFn       CellMaterializer;
    FCellBeforeUnloadFn      CellBeforeUnload;
    FCellAfterUnloadFn       CellAfterUnload;

    std::map<FCellKey, FCellBinding> CellBindings;
    FChunkGroupId                    NextGroupId = 1;
};

} // namespace Maho
