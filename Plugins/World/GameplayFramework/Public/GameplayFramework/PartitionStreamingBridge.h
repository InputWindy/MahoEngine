// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Optional WorldPartition <-> ECS/Scene asynchronous streaming materialization bridge.
///        Only instantiated by `FGameplayFramework<Dim, GameType>` specializations that opt into
///        `bUseWorldPartition == true` (e.g. `<Space3D, OpenWorld>`).
///        Non-streaming games (`<Space2D, FPS>`, `<Space2_5D, MOBA>`) NEVER instantiate this bridge,
///        never spawn a background cell loader thread, and never link `MahoWorldPartition`.
#pragma once

#include <ECS/IECS.h>
#include <Runtime/Async/AsyncHost.h>
#include <Runtime/Async/EventChannel.h>
#include <Runtime/Async/ThreadedServer.h>
#include <Runtime/Async/UniqueFunction.h>
#include <Scene/IScene.h>
#include <WorldPartition/IWorldPartition.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

namespace Maho
{

/// @brief Streaming lifecycle ownership tier for entities materialized by WorldPartition.
enum class EEntityStreamingRoleType : std::uint8_t
{
    Static        = 0, ///< Bound to cell chunk group; bulk-unloaded with zero delta
    CellScoped    = 1, ///< Bound to cell chunk group; dirty state saved to CellDelta on unload & restored on reload
    GlobalRoaming = 2, ///< Lives in KGlobalChunkGroup; survives cell unloads
};

struct FStreamingRoleComponent
{
    EEntityStreamingRoleType Role      = EEntityStreamingRoleType::GlobalRoaming;
    bool                     bDirty    = false;
    std::uint64_t            StateWord = 0;
};

static_assert(std::is_trivially_copyable_v<FStreamingRoleComponent>,
    "FStreamingRoleComponent must stay trivially copyable");

/// @brief Dimensional entity blueprint inside a streamed cell (carries ONLY `Dim`'s transform type!).
template <ESpaceDimType Dim>
struct TCellEntityBlueprint
{
    FEntityGuid                            Guid{};
    EEntityStreamingRoleType               Role = EEntityStreamingRoleType::Static;
    typename TSpaceTraits<Dim>::FTransform Transform{};
    FVec3                                  LocalHalfExtents{ 0.5f, 0.5f, 0.5f };
    std::uint64_t                          InitialStateWord = 0;
};

template <ESpaceDimType Dim>
struct TCellContentPayload
{
    FCellKey                                   Key{};
    std::vector<TCellEntityBlueprint<Dim>>     Entities;
    std::vector<FPackedInstanceCluster>        PackedClusters;
};

struct FEntityStateDelta
{
    FEntityGuid   Guid{};
    std::uint64_t StateWord = 0;
    FVec3d        Position{};
};

struct FSceneCellDelta
{
    FCellKey                       Key{};
    std::uint32_t                  Revision = 0;
    std::vector<FEntityStateDelta> EntityDeltas;
};

template <ESpaceDimType Dim>
using TCellContentLoaderFn = TUniqueFunction<bool(const FCellKey& Key, const FCellDescriptor& Desc,
    TCellContentPayload<Dim>& OutPayload)>;

/// @brief Header-only async streaming bridge connecting `IWorldPartitionSession` to `ISceneGraph` + `IECSRegistry`.
///        Uses `Runtime/Async` (`FThreadedServer` + `TMailbox`) with exception-safe stop & LoadGeneration tracking.
template <ESpaceDimType Dim>
class TPartitionStreamingBridge final : public ICellActivationSink
{
public:
    TPartitionStreamingBridge()
        : LoaderServer("GameplayCellLoader", Detail::AsyncModuleName)
        , CompletedLoads(Detail::AsyncModuleName)
    {
    }

    ~TPartitionStreamingBridge() override
    {
        Shutdown();
    }

    TPartitionStreamingBridge(const TPartitionStreamingBridge&) = delete;
    TPartitionStreamingBridge& operator=(const TPartitionStreamingBridge&) = delete;

    bool Initialize(IECSRegistry& InRegistry, ISceneGraph& InScene,
        IWorldPartitionSession& InPartition, bool bEnableAsyncServer)
    {
        Registry  = &InRegistry;
        Scene     = &InScene;
        Partition = &InPartition;
        bStopping.store(false, std::memory_order_release);

        (void)Registry->RegisterComponent<FStreamingRoleComponent>();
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
            CellBindings.clear();
            CellDeltas.clear();
        }
        catch (...)
        {
        }
        Partition = nullptr;
        Scene     = nullptr;
        Registry  = nullptr;
    }

    void SetCellContentLoader(TCellContentLoaderFn<Dim> Loader)
    {
        std::lock_guard Lock(LoaderMutex);
        CellLoader = std::move(Loader);
    }

    /// @brief Drains completed async loads deterministically and notifies `IWorldPartitionSession`
    ///        with the exact `LoadGen` token (calls `NotifyCellLoadFailed` on failures so cells never hang).
    std::size_t PumpAsyncCellLoads()
    {
        if (Registry == nullptr || Scene == nullptr || Partition == nullptr) { return 0; }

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

    bool PromoteToGlobalRoaming(FEntity Entity)
    {
        if (Registry == nullptr || !Registry->IsAlive(Entity)) { return false; }
        if (auto* Role = Registry->GetComponent<FStreamingRoleComponent>(Entity))
        {
            Role->Role = EEntityStreamingRoleType::GlobalRoaming;
        }
        return Registry->SetEntityPartitionGroup(Entity, KGlobalChunkGroup);
    }

    bool MarkEntityStateDirty(FEntity Entity, std::uint64_t NewStateWord)
    {
        if (Registry == nullptr || !Registry->IsAlive(Entity)) { return false; }
        auto* Role = Registry->GetComponent<FStreamingRoleComponent>(Entity);
        if (Role == nullptr) { return false; }
        Role->StateWord = NewStateWord;
        Role->bDirty    = true;
        return true;
    }

    [[nodiscard]] const FSceneCellDelta* FindCellDelta(const FCellKey& Key) const noexcept
    {
        const auto It = CellDeltas.find(Key);
        return (It != CellDeltas.end()) ? &It->second : nullptr;
    }

    void SetCellDelta(const FSceneCellDelta& Delta) { CellDeltas[Delta.Key] = Delta; }
    void ClearCellDeltas() { CellDeltas.clear(); }

    [[nodiscard]] std::size_t GetSavedCellDeltaCount() const noexcept { return CellDeltas.size(); }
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
        if (Registry == nullptr || Scene == nullptr) { return; }
        auto It = CellBindings.find(Key);
        if (It == CellBindings.end()) { return; }

        const FChunkGroupId GroupId = It->second.GroupId;

        // Export dirty CellScoped deltas before bulk-destroying the chunk group.
        FSceneCellDelta Delta{};
        Delta.Key = Key;
        if (const FSceneCellDelta* Prev = FindCellDelta(Key))
        {
            Delta.Revision = Prev->Revision + 1u;
        }
        else
        {
            Delta.Revision = 1u;
        }

        const IECSRegistry& ConstReg = *Registry;
        ConstReg.Query()
            .WithPartitionGroup(GroupId)
            .WithInactive(true)
            .ForEach([&](FEntity E, const FEntityGuidComponent& G, const FStreamingRoleComponent& Role)
            {
                if (Role.Role != EEntityStreamingRoleType::CellScoped || !Role.bDirty || !G.Guid.IsValid())
                {
                    return;
                }
                FEntityStateDelta Ed{};
                Ed.Guid      = G.Guid;
                Ed.StateWord = Role.StateWord;
                if (const auto* W = ConstReg.GetComponentConst<TWorldTransformComponent<Dim>>(E))
                {
                    Ed.Position = TSpaceTraits<Dim>::GetAbsolutePosition3d(W->Absolute);
                }
                Delta.EntityDeltas.push_back(Ed);
            });

        if (!Delta.EntityDeltas.empty())
        {
            CellDeltas[Key] = std::move(Delta);
        }

        (void)Registry->DestroyPartitionGroup(GroupId);
        (void)Scene->ReconcileDeletedEntities();
        It->second.bMaterialized = false;
        It->second.bActive       = false;
        It->second.Clusters.clear();
    }

private:
    struct FCompletedLoad
    {
        FCellKey                 Key{};
        std::uint64_t            LoadGen    = 0;
        TCellContentPayload<Dim> Payload;
        bool                     bSucceeded = false;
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

    void MaterializeCellPayload(const FCellKey& Key, const TCellContentPayload<Dim>& Payload)
    {
        const FChunkGroupId GroupId = AllocateGroupForCell(Key);
        FCellBinding&       Binding = CellBindings[Key];

        if (Binding.bMaterialized)
        {
            (void)Registry->DestroyPartitionGroup(GroupId);
            (void)Scene->ReconcileDeletedEntities();
            Binding.Clusters.clear();
        }

        Registry->SetPartitionGroupActive(GroupId, false);
        Binding.bActive       = false;
        Binding.bMaterialized = true;
        Binding.Clusters      = Payload.PackedClusters;

        const FSceneCellDelta* SavedDelta = FindCellDelta(Key);

        for (const TCellEntityBlueprint<Dim>& Bp : Payload.Entities)
        {
            if (Bp.Guid.IsValid() && Scene->FindEntityByGuid(Bp.Guid).IsValid())
            {
                continue; // Already alive (e.g., promoted to GlobalRoaming).
            }

            const FChunkGroupId TargetGroup = (Bp.Role == EEntityStreamingRoleType::GlobalRoaming)
                ? KGlobalChunkGroup : GroupId;

            auto Transform      = Bp.Transform;
            std::uint64_t State = Bp.InitialStateWord;
            bool bRestoredDirty = false;

            if (SavedDelta != nullptr && Bp.Role == EEntityStreamingRoleType::CellScoped && Bp.Guid.IsValid())
            {
                for (const FEntityStateDelta& Ed : SavedDelta->EntityDeltas)
                {
                    if (Ed.Guid == Bp.Guid)
                    {
                        State          = Ed.StateWord;
                        bRestoredDirty = true;
                        if constexpr (Dim == ESpaceDimType::Space2D)
                        {
                            Transform.Position = Ed.Position.XY();
                        }
                        else if constexpr (Dim == ESpaceDimType::Space2_5D)
                        {
                            Transform.PlanarPosition = Ed.Position.XY();
                            Transform.Elevation      = Ed.Position.Z;
                        }
                        else
                        {
                            Transform.Position = Ed.Position;
                        }
                        break;
                    }
                }
            }

            const FEntity E = Scene->template SpawnNode<Dim>(Bp.Guid, Transform, Bp.LocalHalfExtents, TargetGroup);
            if (E.IsValid())
            {
                (void)Registry->AddComponent(E, FStreamingRoleComponent{ Bp.Role, bRestoredDirty, State });
            }
        }
    }

    IECSRegistry*           Registry  = nullptr;
    ISceneGraph*            Scene     = nullptr;
    IWorldPartitionSession* Partition = nullptr;

    std::atomic<bool>           bStopping{ false };
    std::atomic<std::size_t>    InFlightLoads{ 0 };
    bool                        bHasAsyncServer = false;
    FThreadedServer             LoaderServer;
    TMailbox<FCompletedLoad>    CompletedLoads;
    mutable std::mutex          LoaderMutex;
    TCellContentLoaderFn<Dim>   CellLoader;

    std::map<FCellKey, FCellBinding>    CellBindings;
    std::map<FCellKey, FSceneCellDelta> CellDeltas;
    FChunkGroupId                       NextGroupId = 1;
};

} // namespace Maho
