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
#include <utility>
#include <vector>

namespace Maho
{

/// Zero disables that limit. Count bounds all completions, including stale ones.
/// Cost uses the loader's project-defined units. One indivisible oversized cell
/// may run alone. Outstanding includes posted, running and undelivered loads.
struct FCellCompletionBudget
{
    std::uint32_t MaxCompletions = 8;
    std::uint64_t MaxMaterializationCost = 0;
    std::uint32_t MaxOutstandingLoads = 32;
};

struct FCellCompletionStats
{
    std::size_t Retired = 0;
    std::size_t Materialized = 0;
    std::size_t Stale = 0;
    std::size_t Failed = 0;
    std::size_t Outstanding = 0;
    std::size_t PeakOutstanding = 0;
    std::uint64_t CostUsed = 0;
    std::uint64_t MaxWaitTicks = 0; // Oldest retired request, in driver advances since admission.
    bool Oversized = false;
};

/// @brief Opaque per-cell load payload carried from the async loader thread back to the main thread.
///        Projects store whatever decoded cell representation they want inside `UserData` (and may
///        also populate engine-neutral `PackedClusters`).
struct FCellLoadedPayload
{
    FCellKey                            Key{};
    std::any                            UserData;
    std::vector<FPackedInstanceCluster> PackedClusters;
    std::uint32_t MaterializationCost = 1; // Values below one are charged as one.
};

/// @brief Runs on the dedicated `GameplayCellLoader` background thread (or synchronously if no
///        `IAsyncRuntime` is installed). Must NOT mutate `IECSRegistry` directly.
using FCellAsyncLoadFn = TUniqueFunction<bool(const FCellKey& Key, const FCellDescriptor& Desc,
    FCellLoadedPayload& OutPayload)>;

/// @brief Runs on the main thread when a cell finishes loading, receiving its dedicated `FChunkGroupId`
///        so the project can spawn whatever ECS entities/components belong to that cell.
///        Return false to reject this load. The bridge runs the unload hooks, destroys
///        the group, notifies the partition and continues with other completions.
///        Exceptions perform the same cleanup and then propagate to the driver.
using FCellMaterializeFn = TUniqueFunction<bool(const FCellKey& Key, FChunkGroupId GroupId,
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

    bool Initialize(IECSRegistry& InRegistry, IWorldPartitionSession& InPartition, bool bEnableAsyncServer,
        FCellCompletionBudget InBudget = {})
    {
        if (Initialized) { return false; }
        Initialized = true;
        Registry  = &InRegistry;
        Budget = InBudget;
        Stats = {};
        Tick = 0;
        bFailed.store(false, std::memory_order_release);
        bStopping.store(false, std::memory_order_release);

        if (bEnableAsyncServer)
        {
            bHasAsyncServer = LoaderServer.Initialize();
            if (!bHasAsyncServer) { Shutdown(); return false; }
        }
        Partition = &InPartition;
        Partition->SetActivationSink(this);
        return true;
    }

    void BeginStop() noexcept
    {
        bStopping.store(true, std::memory_order_release);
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
        // Detaching revokes every generation. A displaced bridge has already
        // forgotten the session and must never disconnect its replacement.
        if (Partition) { Partition->SetActivationSink(nullptr); }
        Batch.clear();
        CompletedLoads.Drain(Batch);
        Batch.clear();
        Cursor = 0;
        Outstanding = 0;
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
        Initialized = false;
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

    /// One allowance across both sides of planning. Synchronous loaders cannot
    /// spend a second allowance in the same tick. Driver-only, non-reentrant.
    void UpdateStreaming(std::uint32_t Loads, std::uint32_t Activations, std::uint32_t Unloads)
    {
        if (!Partition || bStopping.load(std::memory_order_acquire)) { return; }
        FAdvance Guard(*this);
        Consume(Budget);
        (void)Partition->UpdateStreaming(Loads, Activations, Unloads);
        Consume(Budget);
    }

    /// Standalone tools may advance completions without requesting additional cells.
    std::size_t PumpAsyncCellLoads()
    {
        if (!Partition || bStopping.load(std::memory_order_acquire)) { return 0; }
        FAdvance Guard(*this);
        Consume(Budget);
        return Stats.Materialized;
    }

    /// Explicit blocking tool operation. Bypasses per-tick limits.
    void FlushAsyncCellLoads()
    {
        if (!Partition || bStopping.load(std::memory_order_acquire)) { return; }
        FAdvance Guard(*this);
        if (bHasAsyncServer)
        {
            LoaderServer.Flush();
        }
        Consume({0, 0, 0});
    }

    [[nodiscard]] FCellCompletionStats GetCompletionStats() const noexcept
    {
        auto Result = Stats;
        Result.Outstanding = Outstanding;
        return Result;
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

    void OnActivationSinkDetached() noexcept override
    {
        // A new sink may be installed or the session itself may be destroyed.
        // Joining the server and releasing captures remain Shutdown's job.
        BeginStop();
        Partition = nullptr;
        Registry = nullptr;
    }

    bool CanRequestLoad() const noexcept override
    {
        return Registry && !bStopping.load(std::memory_order_acquire)
            && (!Budget.MaxOutstandingLoads || Outstanding < Budget.MaxOutstandingLoads);
    }

    bool OnCellLoadRequested(const FCellKey& Key, const FCellDescriptor& CellDesc, std::uint64_t LoadGen) override
    {
        if (!LoadGen || !CanRequestLoad()) { return false; }
        // Take a snapshot on the driver. Never block later requests on a running loader.
        auto Load = [this, Key, CellDesc, LoadGen, Requested = Tick, Loader = CellLoader]() mutable
        {
            auto Callback = std::move(Loader);
            FCompletedLoad Done{};
            Done.Key         = Key;
            Done.LoadGen     = LoadGen;
            Done.Requested   = Requested;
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

        ++Outstanding;
        Stats.PeakOutstanding = std::max(Stats.PeakOutstanding, Outstanding);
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
        --Outstanding;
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
    struct FAdvance
    {
        explicit FAdvance(FPartitionStreamingBridge& InBridge) : Bridge(InBridge)
        {
            if (Bridge.Advancing) { throw std::logic_error("Reentrant cell streaming update"); }
            Bridge.Advancing = true;
            ++Bridge.Tick;
            Bridge.Stats = {};
            Bridge.Stats.PeakOutstanding = Bridge.Outstanding;
        }
        ~FAdvance() { Bridge.Advancing = false; }
        FPartitionStreamingBridge& Bridge;
    };

    struct FCompletedLoad
    {
        FCellKey           Key{};
        std::uint64_t      LoadGen    = 0;
        std::uint64_t      Requested  = 0;
        FCellLoadedPayload Payload;
        bool               bSucceeded = false;
    };

    void Consume(const FCellCompletionBudget& Limits)
    {
        if (bFailed.load(std::memory_order_acquire)) { throw std::runtime_error("Cell streaming failed"); }
        while (Outstanding && !bStopping.load(std::memory_order_acquire)
            && (!Limits.MaxCompletions || Stats.Retired < Limits.MaxCompletions))
        {
            if (Cursor == Batch.size())
            {
                // Finish the retained cohort first. Later low keys never overtake it.
                Batch.clear();
                Cursor = 0;
                CompletedLoads.Drain(Batch);
                if (Batch.empty()) { return; }
                std::sort(Batch.begin(), Batch.end(), [](const FCompletedLoad& A, const FCompletedLoad& B)
                {
                    return (A.Key != B.Key) ? (A.Key < B.Key) : (A.LoadGen < B.LoadGen);
                });
            }
            const auto& Next = Batch[Cursor];
            const bool Live = Partition->GetCellLoadGeneration(Next.Key) == Next.LoadGen
                && Partition->GetCellState(Next.Key) == ECellStateType::Loading;
            const auto Cost = std::max(1u, Next.Payload.MaterializationCost);
            const auto Cap = Limits.MaxMaterializationCost;
            if (Live && Next.bSucceeded && Cap && Stats.CostUsed
                && (Stats.CostUsed >= Cap || Cost > Cap - Stats.CostUsed)) { return; }

            // Move out each retired payload to release it immediately, including
            // on exceptions. Unvisited completions remain owned by the bridge.
            auto Item = std::move(Batch[Cursor++]);
            --Outstanding;
            ++Stats.Retired;
            Stats.MaxWaitTicks = std::max(Stats.MaxWaitTicks, Tick - Item.Requested);
            if (!Live) { ++Stats.Stale; continue; }
            if (!Item.bSucceeded)
            {
                ++Stats.Failed;
                (void)Partition->NotifyCellLoadFailed(Item.Key, Item.LoadGen);
                continue;
            }
            Stats.CostUsed += Cost;
            Stats.Oversized |= Cap && Cost > Cap;
            bool Accepted = false;
            try
            {
                Accepted = MaterializeCellPayload(Item.Key, Item.Payload);
                if (Accepted && !Partition->NotifyCellLoaded(Item.Key, Item.LoadGen))
                {
                    OnCellUnloadRequested(Item.Key);
                    ++Stats.Stale;
                    continue;
                }
            }
            catch (...)
            {
                ++Stats.Failed;
                OnCellUnloadRequested(Item.Key);
                (void)Partition->NotifyCellLoadFailed(Item.Key, Item.LoadGen);
                throw;
            }
            if (!Accepted)
            {
                ++Stats.Failed;
                OnCellUnloadRequested(Item.Key);
                (void)Partition->NotifyCellLoadFailed(Item.Key, Item.LoadGen);
                continue;
            }
            ++Stats.Materialized;
        }
    }

    struct FCellBinding
    {
        FChunkGroupId                       GroupId       = KGlobalChunkGroup;
        bool                                bActive       = false;
        std::vector<FPackedInstanceCluster> Clusters;
    };

    [[nodiscard]] bool MaterializeCellPayload(const FCellKey& Key, const FCellLoadedPayload& Payload)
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

        return !CellMaterializer || CellMaterializer(Key, GroupId, *Registry, Payload);
    }

    IECSRegistry*           Registry  = nullptr;
    IWorldPartitionSession* Partition = nullptr;
    bool                    Initialized = false;

    std::atomic<bool>        bStopping{ false };
    std::atomic<bool>        bFailed{ false };
    std::atomic<std::size_t> InFlightLoads{ 0 };
    bool                     bHasAsyncServer = false;
    FThreadedServer          LoaderServer;
    TMailbox<FCompletedLoad> CompletedLoads;
    FCellCompletionBudget    Budget{};
    FCellCompletionStats     Stats{};
    std::vector<FCompletedLoad> Batch;
    std::size_t              Cursor = 0;
    std::size_t              Outstanding = 0;
    std::uint64_t            Tick = 0;
    bool                     Advancing = false;
    std::shared_ptr<FCellAsyncLoadFn> CellLoader;

    FCellMaterializeFn       CellMaterializer;
    FCellBeforeUnloadFn      CellBeforeUnload;
    FCellAfterUnloadFn       CellAfterUnload;

    std::map<FCellKey, FCellBinding> CellBindings;
    FChunkGroupId                    NextGroupId = 1;
};

} // namespace Maho
