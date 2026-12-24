// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Component-agnostic WorldPartition <-> ECS asynchronous streaming orchestrator.
///        Only instantiated by `TGameplayFramework<Dim, GameType>` specializations that opt into
///        `bUseWorldPartition == true` (e.g. `<Space3D, OpenWorld>`).
///        Handles dedicated `FThreadedServer` async cell loading, `TMailbox` completion marshalling,
///        `LoadGeneration` stale-load rejection, exception-safe failure recovery, and per-cell
///        ECS `FChunkGroupId` activation/deactivation/destruction — while delegating concrete
///        entity/component materialization & delta persistence to project-supplied callbacks.
///        ZERO hard-coded ECS components and ZERO `IScene` dependency.
#pragma once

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
#include <mutex>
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
        Registry  = &InRegistry;
        Partition = &InPartition;
        bStopping.store(false, std::memory_order_release);

        Partition->SetActivationSink(this);

        if (bEnableAsyncServer)
        {
            bHasAsyncServer = LoaderServer.Initialize();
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
        try
        {
            if (bHasAsyncServer)
            {
                LoaderServer.Shutdown();
                bHasAsyncServer = false;
            }
            if (Partition != nullptr)
            {
                Partition->SetActivationSink(nullptr);
            }
            CompletedLoads.Clear();
            {
                std::lock_guard Lock(LoaderMutex);
                CellLoader = {};
            }
            CellMaterializer  = {};
            CellBeforeUnload  = {};
            CellAfterUnload   = {};
            CellBindings.clear();
        }
        catch (...)
        {
        }
        Partition = nullptr;
        Registry  = nullptr;
    }

    void SetCellLoader(FCellAsyncLoadFn Loader)
    {
        std::lock_guard Lock(LoaderMutex);
        CellLoader = std::move(Loader);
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

            MaterializeCellPayload(Item.Key, Item.Payload);
            (void)Partition->NotifyCellLoaded(Item.Key, Item.LoadGen);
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
        if (bStopping.load(std::memory_order_acquire)) { return false; }
        (void)AllocateGroupForCell(Key);

        bool bHasLoader = false;
        {
            std::lock_guard Lock(LoaderMutex);
            bHasLoader = static_cast<bool>(CellLoader);
        }

        if (!bHasLoader)
        {
            FCompletedLoad Done{};
            Done.Key         = Key;
            Done.LoadGen     = LoadGen;
            Done.Payload.Key = Key;
            Done.bSucceeded  = true;
            CompletedLoads.Push(std::move(Done));
            return true;
        }

        if (bHasAsyncServer)
        {
            InFlightLoads.fetch_add(1, std::memory_order_acq_rel);
            const bool bPosted = LoaderServer.TryPost([this, Key, CellDesc, LoadGen]()
            {
                struct FInFlightGuard
                {
                    std::atomic<std::size_t>& Counter;
                    ~FInFlightGuard() { Counter.fetch_sub(1, std::memory_order_acq_rel); }
                } Guard{ InFlightLoads };

                FCompletedLoad Done{};
                Done.Key         = Key;
                Done.LoadGen     = LoadGen;
                Done.Payload.Key = Key;
                try
                {
                    std::lock_guard Lock(LoaderMutex);
                    if (CellLoader && !bStopping.load(std::memory_order_acquire))
                    {
                        Done.bSucceeded = CellLoader(Key, CellDesc, Done.Payload);
                    }
                }
                catch (...)
                {
                    Done.bSucceeded = false;
                }
                CompletedLoads.Push(std::move(Done));
            });
            if (!bPosted)
            {
                InFlightLoads.fetch_sub(1, std::memory_order_acq_rel);
                return false;
            }
            return true;
        }

        // Synchronous fallback when no Runtime Async host is running.
        FCompletedLoad Done{};
        Done.Key         = Key;
        Done.LoadGen     = LoadGen;
        Done.Payload.Key = Key;
        try
        {
            std::lock_guard Lock(LoaderMutex);
            if (CellLoader) { Done.bSucceeded = CellLoader(Key, CellDesc, Done.Payload); }
        }
        catch (...)
        {
            Done.bSucceeded = false;
        }
        CompletedLoads.Push(std::move(Done));
        return true;
    }

    bool OnCellActivateRequested(const FCellKey& Key, const FCellDescriptor&) override
    {
        if (Registry == nullptr) { return false; }
        auto It = CellBindings.find(Key);
        if (It == CellBindings.end())
        {
            (void)AllocateGroupForCell(Key);
            It = CellBindings.find(Key);
        }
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
        auto It = CellBindings.find(Key);
        if (It == CellBindings.end()) { return; }

        const FChunkGroupId GroupId = It->second.GroupId;
        if (CellBeforeUnload)
        {
            CellBeforeUnload(Key, GroupId, *Registry);
        }

        (void)Registry->DestroyPartitionGroup(GroupId);

        if (CellAfterUnload)
        {
            CellAfterUnload(Key, GroupId, *Registry);
        }

        It->second.bMaterialized = false;
        It->second.bActive       = false;
        It->second.Clusters.clear();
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
        bool                                bMaterialized = false;
        bool                                bActive       = false;
        std::vector<FPackedInstanceCluster> Clusters;
    };

    FChunkGroupId AllocateGroupForCell(const FCellKey& Key)
    {
        auto It = CellBindings.find(Key);
        if (It != CellBindings.end()) { return It->second.GroupId; }
        FCellBinding Binding{};
        Binding.GroupId = NextGroupId++;
        CellBindings.emplace(Key, std::move(Binding));
        return NextGroupId - 1u;
    }

    void MaterializeCellPayload(const FCellKey& Key, const FCellLoadedPayload& Payload)
    {
        const FChunkGroupId GroupId = AllocateGroupForCell(Key);
        FCellBinding&       Binding = CellBindings[Key];

        if (Binding.bMaterialized)
        {
            (void)Registry->DestroyPartitionGroup(GroupId);
            if (CellAfterUnload)
            {
                CellAfterUnload(Key, GroupId, *Registry);
            }
            Binding.Clusters.clear();
        }

        Registry->SetPartitionGroupActive(GroupId, false);
        Binding.bActive       = false;
        Binding.bMaterialized = true;
        Binding.Clusters      = Payload.PackedClusters;

        if (CellMaterializer)
        {
            CellMaterializer(Key, GroupId, *Registry, Payload);
        }
    }

    IECSRegistry*           Registry  = nullptr;
    IWorldPartitionSession* Partition = nullptr;

    std::atomic<bool>        bStopping{ false };
    std::atomic<std::size_t> InFlightLoads{ 0 };
    bool                     bHasAsyncServer = false;
    FThreadedServer          LoaderServer;
    TMailbox<FCompletedLoad> CompletedLoads;
    mutable std::mutex       LoaderMutex;
    FCellAsyncLoadFn         CellLoader;

    FCellMaterializeFn       CellMaterializer;
    FCellBeforeUnloadFn      CellBeforeUnload;
    FCellAfterUnloadFn       CellAfterUnload;

    std::map<FCellKey, FCellBinding> CellBindings;
    FChunkGroupId                    NextGroupId = 1;
};

} // namespace Maho
