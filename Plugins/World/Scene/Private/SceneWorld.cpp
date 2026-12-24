// Copyright (c) 2026 Maho Engine contributors.
#include "SceneWorld.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace Maho::SceneDetail
{
namespace
{

[[nodiscard]] FAabb3 MakeBoundsFromCenterExtent(const FVec3& Center, const FVec3& HalfExt) noexcept
{
    const FVec3 E{ std::abs(HalfExt.X), std::abs(HalfExt.Y), std::abs(HalfExt.Z) };
    return FAabb3{ Center - E, Center + E };
}

} // namespace

CSceneWorld::CSceneWorld(const FSceneWorldDesc& InDesc,
    IECSRegistry* InRegistry,
    IWorldPartitionSession* InPartition,
    ISpatialTree* InSpatialTree,
    bool bUseAsyncLoader)
    : Desc(InDesc)
    , Registry(InRegistry)
    , Partition(InPartition)
    , SpatialTree(InSpatialTree)
    , LoaderServer("SceneCellLoader", MAHO_LOGICAL_MODULE_NAME)
    , CompletedLoads(MAHO_LOGICAL_MODULE_NAME)
{
    if (Partition != nullptr)
    {
        Partition->ConfigureLwc(Desc.LwcPolicy, Desc.RebaseAxes,
            Desc.TileSize, Desc.RebaseThreshold, Desc.SnapCellSize);
        Partition->SetActivationSink(this);
    }

    if (bUseAsyncLoader)
    {
        bHasAsyncServer = LoaderServer.Initialize();
    }
}

CSceneWorld::~CSceneWorld()
{
    BeginStop();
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
}

void CSceneWorld::BeginStop() noexcept
{
    bStopping.store(true, std::memory_order_release);
}

bool CSceneWorld::IsStopReady() const noexcept
{
    return InFlightLoads.load(std::memory_order_acquire) == 0;
}

void CSceneWorld::SetCellContentLoader(FCellContentLoaderFn Loader)
{
    std::lock_guard Lock(LoaderMutex);
    CellLoader = std::move(Loader);
}

FPartitionGroupId CSceneWorld::AllocatePartitionGroupForCell(const FCellKey& Key)
{
    auto It = CellBindings.find(Key);
    if (It != CellBindings.end())
    {
        return It->second.GroupId;
    }
    FCellBinding Binding;
    Binding.GroupId = NextPartitionGroupId++;
    CellBindings.emplace(Key, std::move(Binding));
    return NextPartitionGroupId - 1;
}

bool CSceneWorld::OnCellLoadRequested(const FCellKey& Key, const FCellDescriptor& CellDesc)
{
    if (bStopping.load(std::memory_order_acquire))
    {
        return false;
    }

    (void)AllocatePartitionGroupForCell(Key);

    bool bHasLoader = false;
    {
        std::lock_guard Lock(LoaderMutex);
        bHasLoader = static_cast<bool>(CellLoader);
    }

    if (!bHasLoader)
    {
        FCompletedCellLoad Done;
        Done.Key        = Key;
        Done.Payload.Key = Key;
        Done.bSucceeded = true;
        CompletedLoads.Push(std::move(Done));
        return true;
    }

    if (bHasAsyncServer)
    {
        InFlightLoads.fetch_add(1, std::memory_order_acq_rel);
        const bool bPosted = LoaderServer.TryPost([this, Key, CellDesc]()
        {
            FCompletedCellLoad Done;
            Done.Key         = Key;
            Done.Payload.Key = Key;
            {
                std::lock_guard Lock(LoaderMutex);
                if (CellLoader)
                {
                    Done.bSucceeded = CellLoader(Key, CellDesc, Done.Payload);
                }
            }
            CompletedLoads.Push(std::move(Done));
            InFlightLoads.fetch_sub(1, std::memory_order_acq_rel);
        });
        if (!bPosted)
        {
            InFlightLoads.fetch_sub(1, std::memory_order_acq_rel);
            return false;
        }
        return true;
    }

    // Synchronous fallback when running under a Core-only host without Runtime Async threadpool.
    FCompletedCellLoad Done;
    Done.Key         = Key;
    Done.Payload.Key = Key;
    {
        std::lock_guard Lock(LoaderMutex);
        if (CellLoader)
        {
            Done.bSucceeded = CellLoader(Key, CellDesc, Done.Payload);
        }
    }
    CompletedLoads.Push(std::move(Done));
    return true;
}

std::size_t CSceneWorld::PumpAsyncCellLoads()
{
    std::vector<FCompletedCellLoad> Batch;
    CompletedLoads.Drain(Batch);
    if (Batch.empty())
    {
        return 0;
    }

    // Sort deterministically by FCellKey so async completion timing never changes entity creation order.
    std::sort(Batch.begin(), Batch.end(),
        [](const FCompletedCellLoad& A, const FCompletedCellLoad& B) { return A.Key < B.Key; });

    std::size_t Processed = 0;
    for (const FCompletedCellLoad& Item : Batch)
    {
        if (!Item.bSucceeded)
        {
            continue;
        }
        MaterializeCellPayload(Item.Key, Item.Payload);
        if (Partition != nullptr)
        {
            (void)Partition->NotifyCellLoaded(Item.Key);
        }
        ++Processed;
    }
    return Processed;
}

void CSceneWorld::FlushAsyncCellLoads()
{
    if (bHasAsyncServer)
    {
        LoaderServer.Flush();
    }
    (void)PumpAsyncCellLoads();
}

void CSceneWorld::MaterializeCellPayload(const FCellKey& Key, const FCellContentPayload& Payload)
{
    const FPartitionGroupId GroupId = AllocatePartitionGroupForCell(Key);
    FCellBinding& Binding = CellBindings[Key];

    // If cell was reloaded while still materialized, clear old cell-scoped chunks first.
    if (Binding.bMaterialized)
    {
        (void)Registry->DestroyPartitionGroup(GroupId);
        Binding.Clusters.clear();
    }

    // Loaded cells start inactive until WorldPartition explicitly calls OnCellActivateRequested.
    Registry->SetPartitionGroupActive(GroupId, false);
    Binding.bActive       = false;
    Binding.bMaterialized = true;
    Binding.Clusters      = Payload.PackedClusters;

    const FSceneCellDelta* SavedDelta = FindCellDelta(Key);

    for (const FCellEntityBlueprint& Bp : Payload.Entities)
    {
        if (Bp.Guid.IsValid() && FindEntityByGuid(Bp.Guid).IsValid())
        {
            // Already alive (e.g. promoted to GlobalRoaming): do not duplicate.
            continue;
        }

        std::uint64_t EffectiveState = Bp.InitialStateWord;
        FTransform2D  T2             = Bp.Transform2D;
        FTransform2_5D T25           = Bp.Transform2_5D;
        FTransform3D  T3             = Bp.Transform3D;

        if (SavedDelta != nullptr && Bp.Role == EEntityStreamingRoleType::CellScoped && Bp.Guid.IsValid())
        {
            for (const FEntityStateDelta& Delta : SavedDelta->EntityDeltas)
            {
                if (Delta.Guid == Bp.Guid)
                {
                    EffectiveState    = Delta.StateWord;
                    T2.Position       = { Delta.Position.X, Delta.Position.Y };
                    T25.PlanarPosition = { Delta.Position.X, Delta.Position.Y };
                    T25.Elevation     = Delta.Position.Z;
                    T3.Position       = Delta.Position;
                    break;
                }
            }
        }

        const FPartitionGroupId TargetGroup =
            (Bp.Role == EEntityStreamingRoleType::GlobalRoaming) ? KGlobalPartitionGroup : GroupId;

        FEntity Created = KInvalidEntity;
        switch (Desc.Dimension)
        {
        case ESpaceDimType::Space2D:
            Created = SpawnEntity2D(Bp.Guid, T2, { Bp.LocalHalfExtents.X, Bp.LocalHalfExtents.Y }, Bp.Role, TargetGroup);
            break;
        case ESpaceDimType::Space2_5D:
            Created = SpawnEntity2_5D(Bp.Guid, T25, Bp.LocalHalfExtents, Bp.Role, TargetGroup);
            break;
        case ESpaceDimType::Space3D:
            Created = SpawnEntity3D(Bp.Guid, T3, Bp.LocalHalfExtents, Bp.Role, TargetGroup);
            break;
        }

        if (Created.IsValid())
        {
            if (auto* RoleComp = Registry->GetComponent<FStreamingRoleComponent>(Created))
            {
                RoleComp->StateWord = EffectiveState;
                RoleComp->bDirty    = false;
            }
        }
    }
}

bool CSceneWorld::OnCellActivateRequested(const FCellKey& Key, const FCellDescriptor&)
{
    auto It = CellBindings.find(Key);
    if (It == CellBindings.end())
    {
        return true;
    }
    FCellBinding& Binding = It->second;
    Binding.bActive = true;
    Registry->SetPartitionGroupActive(Binding.GroupId, true);

    // Re-insert active cell entities into SpatialTree immediately on next SyncSpatialBounds.
    if (SpatialTree != nullptr)
    {
        Registry->Query()
            .WithPartitionGroup(Binding.GroupId)
            .ForEach([&](FEntity Entity, FSpatialBoundsComponent& Bounds)
            {
                if (Bounds.SpatialProxyId == KSpatialInvalidHandle && Bounds.RelativeWorldAabb.IsValid())
                {
                    Bounds.SpatialProxyId = SpatialTree->Insert(Bounds.RelativeWorldAabb, PackEntityKey(Entity));
                }
            });
    }
    return true;
}

void CSceneWorld::OnCellDeactivateRequested(const FCellKey& Key)
{
    auto It = CellBindings.find(Key);
    if (It == CellBindings.end())
    {
        return;
    }
    FCellBinding& Binding = It->second;
    if (SpatialTree != nullptr)
    {
        Registry->Query()
            .WithPartitionGroup(Binding.GroupId)
            .WithInactive(true)
            .ForEach([&](FSpatialBoundsComponent& Bounds)
            {
                if (Bounds.SpatialProxyId != KSpatialInvalidHandle)
                {
                    (void)SpatialTree->Remove(Bounds.SpatialProxyId);
                    Bounds.SpatialProxyId = KSpatialInvalidHandle;
                }
            });
    }
    Binding.bActive = false;
    Registry->SetPartitionGroupActive(Binding.GroupId, false);
}

void CSceneWorld::OnCellUnloadRequested(const FCellKey& Key)
{
    auto It = CellBindings.find(Key);
    if (It == CellBindings.end())
    {
        return;
    }
    FCellBinding& Binding = It->second;
    const FPartitionGroupId GroupId = Binding.GroupId;

    // 1. Export CellScoped dirty entity deltas & clean Guid/SpatialTree references before O(Chunk) destroy.
    FSceneCellDelta* DeltaSlot = nullptr;
    auto EnsureDeltaSlot = [&]() -> FSceneCellDelta&
    {
        if (DeltaSlot == nullptr)
        {
            FSceneCellDelta& Slot = CellDeltas[Key];
            Slot.Key = Key;
            ++Slot.Revision;
            DeltaSlot = &Slot;
        }
        return *DeltaSlot;
    };

    Registry->Query()
        .WithPartitionGroup(GroupId)
        .WithInactive(true)
        .ForEach([&](FEntity Entity, const FEntityGuidComponent& GuidComp,
                     const FStreamingRoleComponent& RoleComp, FSpatialBoundsComponent& Bounds)
        {
            if (Bounds.SpatialProxyId != KSpatialInvalidHandle && SpatialTree != nullptr)
            {
                (void)SpatialTree->Remove(Bounds.SpatialProxyId);
                Bounds.SpatialProxyId = KSpatialInvalidHandle;
            }

            if (RoleComp.Role == EEntityStreamingRoleType::CellScoped && RoleComp.bDirty && GuidComp.Guid.IsValid())
            {
                FVec3d Pos{};
                if (Desc.Dimension == ESpaceDimType::Space2D)
                {
                    if (const auto* T = Registry->GetComponent<FLocalTransform2DComponent>(Entity))
                    {
                        Pos = { T->Value.Position.X, T->Value.Position.Y, 0.0 };
                    }
                }
                else if (Desc.Dimension == ESpaceDimType::Space2_5D)
                {
                    if (const auto* T = Registry->GetComponent<FLocalTransform2_5DComponent>(Entity))
                    {
                        Pos = T->Value.ToAbsolute3d();
                    }
                }
                else
                {
                    if (const auto* T = Registry->GetComponent<FLocalTransform3DComponent>(Entity))
                    {
                        Pos = T->Value.Position;
                    }
                }

                FSceneCellDelta& Delta = EnsureDeltaSlot();
                bool bUpdated = false;
                for (FEntityStateDelta& Entry : Delta.EntityDeltas)
                {
                    if (Entry.Guid == GuidComp.Guid)
                    {
                        Entry.StateWord = RoleComp.StateWord;
                        Entry.Position  = Pos;
                        bUpdated        = true;
                        break;
                    }
                }
                if (!bUpdated)
                {
                    Delta.EntityDeltas.push_back(FEntityStateDelta{ GuidComp.Guid, RoleComp.StateWord, Pos });
                }
            }

            if (GuidComp.Guid.IsValid())
            {
                auto GIt = GuidToEntity.find(GuidComp.Guid);
                if (GIt != GuidToEntity.end() && GIt->second == Entity)
                {
                    GuidToEntity.erase(GIt);
                }
            }
        });

    // 2. O(Chunk) bulk destruction of the cell's partition group (GlobalRoaming entities are untouched).
    (void)Registry->DestroyPartitionGroup(GroupId);
    Binding.bActive       = false;
    Binding.bMaterialized = false;
    Binding.Clusters.clear();
}

FEntity CSceneWorld::SpawnEntity2D(const FEntityGuid& Guid, const FTransform2D& Local,
    const FVec2& HalfExtents, EEntityStreamingRoleType Role, FPartitionGroupId PartitionGroup)
{
    const FWorldOriginState Origin = (Partition != nullptr) ? Partition->GetWorldOriginState() : FWorldOriginState{};
    const FVec2 RelPos = Origin.ToRelativeFloat2D(Local.Position);
    const FVec3 Rel3{ RelPos.X, RelPos.Y, 0.0f };
    const FVec3 Half3{ HalfExtents.X, HalfExtents.Y, 0.0f };

    FSpatialBoundsComponent BoundsComp{};
    BoundsComp.LocalHalfExtents  = Half3;
    BoundsComp.RelativeWorldAabb = MakeBoundsFromCenterExtent(Rel3, Half3);
    BoundsComp.SpatialProxyId    = KSpatialInvalidHandle;

    const FEntity Entity = Registry->CreateEntityInPartition(PartitionGroup,
        FEntityGuidComponent{ Guid },
        FStreamingRoleComponent{ Role, false, 0 },
        FHierarchyComponent{ KInvalidEntity, 0 },
        FLocalTransform2DComponent{ Local },
        FWorldTransform2DComponent{ Local, RelPos },
        BoundsComp);

    if (!Entity.IsValid())
    {
        return KInvalidEntity;
    }
    if (Guid.IsValid())
    {
        GuidToEntity[Guid] = Entity;
    }
    if (SpatialTree != nullptr && Registry->IsPartitionGroupActive(PartitionGroup))
    {
        if (auto* B = Registry->GetComponent<FSpatialBoundsComponent>(Entity))
        {
            B->SpatialProxyId = SpatialTree->Insert(B->RelativeWorldAabb, PackEntityKey(Entity));
        }
    }
    return Entity;
}

FEntity CSceneWorld::SpawnEntity2_5D(const FEntityGuid& Guid, const FTransform2_5D& Local,
    const FVec3& HalfExtents, EEntityStreamingRoleType Role, FPartitionGroupId PartitionGroup)
{
    const FWorldOriginState Origin = (Partition != nullptr) ? Partition->GetWorldOriginState() : FWorldOriginState{};
    const FVec3 RelPos = Origin.ToRelativeFloat(Local.ToAbsolute3d());

    FSpatialBoundsComponent BoundsComp{};
    BoundsComp.LocalHalfExtents  = HalfExtents;
    BoundsComp.RelativeWorldAabb = MakeBoundsFromCenterExtent(RelPos, HalfExtents);
    BoundsComp.SpatialProxyId    = KSpatialInvalidHandle;

    const FEntity Entity = Registry->CreateEntityInPartition(PartitionGroup,
        FEntityGuidComponent{ Guid },
        FStreamingRoleComponent{ Role, false, 0 },
        FHierarchyComponent{ KInvalidEntity, 0 },
        FLocalTransform2_5DComponent{ Local },
        FWorldTransform2_5DComponent{ Local, RelPos },
        BoundsComp);

    if (!Entity.IsValid())
    {
        return KInvalidEntity;
    }
    if (Guid.IsValid())
    {
        GuidToEntity[Guid] = Entity;
    }
    if (SpatialTree != nullptr && Registry->IsPartitionGroupActive(PartitionGroup))
    {
        if (auto* B = Registry->GetComponent<FSpatialBoundsComponent>(Entity))
        {
            B->SpatialProxyId = SpatialTree->Insert(B->RelativeWorldAabb, PackEntityKey(Entity));
        }
    }
    return Entity;
}

FEntity CSceneWorld::SpawnEntity3D(const FEntityGuid& Guid, const FTransform3D& Local,
    const FVec3& HalfExtents, EEntityStreamingRoleType Role, FPartitionGroupId PartitionGroup)
{
    const FWorldOriginState Origin = (Partition != nullptr) ? Partition->GetWorldOriginState() : FWorldOriginState{};
    const FVec3 RelPos = Origin.ToRelativeFloat(Local.Position);

    FSpatialBoundsComponent BoundsComp{};
    BoundsComp.LocalHalfExtents  = HalfExtents;
    BoundsComp.RelativeWorldAabb = MakeBoundsFromCenterExtent(RelPos, HalfExtents);
    BoundsComp.SpatialProxyId    = KSpatialInvalidHandle;

    const FEntity Entity = Registry->CreateEntityInPartition(PartitionGroup,
        FEntityGuidComponent{ Guid },
        FStreamingRoleComponent{ Role, false, 0 },
        FHierarchyComponent{ KInvalidEntity, 0 },
        FLocalTransform3DComponent{ Local },
        FWorldTransform3DComponent{ Local, RelPos },
        BoundsComp);

    if (!Entity.IsValid())
    {
        return KInvalidEntity;
    }
    if (Guid.IsValid())
    {
        GuidToEntity[Guid] = Entity;
    }
    if (SpatialTree != nullptr && Registry->IsPartitionGroupActive(PartitionGroup))
    {
        if (auto* B = Registry->GetComponent<FSpatialBoundsComponent>(Entity))
        {
            B->SpatialProxyId = SpatialTree->Insert(B->RelativeWorldAabb, PackEntityKey(Entity));
        }
    }
    return Entity;
}

void CSceneWorld::RemoveEntityFromSpatialTree(FEntity Entity)
{
    if (SpatialTree == nullptr || !Registry->IsAlive(Entity))
    {
        return;
    }
    if (auto* Bounds = Registry->GetComponent<FSpatialBoundsComponent>(Entity))
    {
        if (Bounds->SpatialProxyId != KSpatialInvalidHandle)
        {
            (void)SpatialTree->Remove(Bounds->SpatialProxyId);
            Bounds->SpatialProxyId = KSpatialInvalidHandle;
        }
    }
}

bool CSceneWorld::DestroyEntity(FEntity Entity)
{
    if (!Registry->IsAlive(Entity))
    {
        return false;
    }
    RemoveEntityFromSpatialTree(Entity);
    if (const auto* GuidComp = Registry->GetComponent<FEntityGuidComponent>(Entity))
    {
        if (GuidComp->Guid.IsValid())
        {
            auto It = GuidToEntity.find(GuidComp->Guid);
            if (It != GuidToEntity.end() && It->second == Entity)
            {
                GuidToEntity.erase(It);
            }
        }
    }
    return Registry->DestroyEntity(Entity);
}

FEntity CSceneWorld::FindEntityByGuid(const FEntityGuid& Guid) const noexcept
{
    const auto It = GuidToEntity.find(Guid);
    if (It == GuidToEntity.end() || !Registry->IsAlive(It->second))
    {
        return KInvalidEntity;
    }
    return It->second;
}

bool CSceneWorld::SetParent(FEntity Child, FEntity Parent)
{
    if (!Registry->IsAlive(Child))
    {
        return false;
    }
    auto* ChildH = Registry->GetComponent<FHierarchyComponent>(Child);
    if (ChildH == nullptr)
    {
        return false;
    }
    if (!Parent.IsValid())
    {
        ChildH->Parent = KInvalidEntity;
        ChildH->Depth  = 0;
        return true;
    }
    if (Child == Parent || !Registry->IsAlive(Parent))
    {
        return false;
    }

    // Cycle check and depth computation
    std::uint32_t Depth = 1;
    FEntity Cursor = Parent;
    while (Cursor.IsValid())
    {
        if (Cursor == Child || Depth > 128u)
        {
            return false;
        }
        const auto* H = Registry->GetComponent<FHierarchyComponent>(Cursor);
        if (H == nullptr || !H->Parent.IsValid())
        {
            break;
        }
        Cursor = H->Parent;
        ++Depth;
    }

    ChildH->Parent = Parent;
    ChildH->Depth  = Depth;
    return true;
}

bool CSceneWorld::PromoteToGlobalRoaming(FEntity Entity)
{
    if (!Registry->IsAlive(Entity))
    {
        return false;
    }
    if (auto* Role = Registry->GetComponent<FStreamingRoleComponent>(Entity))
    {
        Role->Role = EEntityStreamingRoleType::GlobalRoaming;
    }
    return Registry->SetEntityPartitionGroup(Entity, KGlobalPartitionGroup);
}

bool CSceneWorld::MarkEntityStateDirty(FEntity Entity, std::uint64_t NewStateWord)
{
    if (!Registry->IsAlive(Entity))
    {
        return false;
    }
    auto* Role = Registry->GetComponent<FStreamingRoleComponent>(Entity);
    if (Role == nullptr)
    {
        return false;
    }
    Role->StateWord = NewStateWord;
    Role->bDirty    = true;
    return true;
}

const FSceneCellDelta* CSceneWorld::FindCellDelta(const FCellKey& Key) const noexcept
{
    const auto It = CellDeltas.find(Key);
    return (It != CellDeltas.end()) ? &It->second : nullptr;
}

void CSceneWorld::SetCellDelta(const FSceneCellDelta& Delta)
{
    CellDeltas[Delta.Key] = Delta;
}

void CSceneWorld::ClearCellDeltas()
{
    CellDeltas.clear();
}

void CSceneWorld::ApplyOriginRebaseEvents()
{
    if (Partition == nullptr)
    {
        return;
    }
    std::vector<FWorldOriginRebaseEvent> Events;
    if (Partition->ReadOriginRebaseEvents(OriginCursor, Events) == 0)
    {
        return;
    }

    FVec3d TotalDelta{};
    for (const FWorldOriginRebaseEvent& Ev : Events)
    {
        TotalDelta += Ev.Delta;
        ++RebaseEventsApplied;
    }

    if (SpatialTree != nullptr)
    {
        SpatialTree->ShiftOrigin(TotalDelta.ToFloat());
    }
}

void CSceneWorld::PropagateTransforms(FTaskSystem* Tasks)
{
    const FWorldOriginState Origin = (Partition != nullptr) ? Partition->GetWorldOriginState() : FWorldOriginState{};

    // Discover maximum hierarchy depth in active chunks.
    std::uint32_t MaxDepth = 0;
    Registry->Query().ForEach([&](const FHierarchyComponent& H)
    {
        if (H.Depth > MaxDepth)
        {
            MaxDepth = H.Depth;
        }
    });

    const auto RunLevel2D = [&](std::uint32_t TargetDepth)
    {
        auto Body = [this, TargetDepth, Origin](const FHierarchyComponent& H,
                                                const FLocalTransform2DComponent& Local,
                                                FWorldTransform2DComponent& World,
                                                FSpatialBoundsComponent& Bounds)
        {
            if (H.Depth != TargetDepth)
            {
                return;
            }
            if (TargetDepth == 0 || !H.Parent.IsValid() || !Registry->IsAlive(H.Parent))
            {
                World.Absolute = Local.Value;
            }
            else if (const auto* ParentW = Registry->GetComponent<FWorldTransform2DComponent>(H.Parent))
            {
                World.Absolute = TSpaceTraits<ESpaceDimType::Space2D>::ComposeTransform(ParentW->Absolute, Local.Value);
            }
            else
            {
                World.Absolute = Local.Value;
            }
            World.RelativePosition   = Origin.ToRelativeFloat2D(World.Absolute.Position);
            Bounds.RelativeWorldAabb = MakeBoundsFromCenterExtent(
                FVec3{ World.RelativePosition.X, World.RelativePosition.Y, 0.0f }, Bounds.LocalHalfExtents);
        };

        if (Tasks != nullptr)
        {
            (void)Registry->Query().ScheduleParallel(*Tasks, "Scene.Transform2D", Body);
            Tasks->Wait();
        }
        else
        {
            Registry->Query().ForEach(Body);
        }
    };

    const auto RunLevel2_5D = [&](std::uint32_t TargetDepth)
    {
        auto Body = [this, TargetDepth, Origin](const FHierarchyComponent& H,
                                                const FLocalTransform2_5DComponent& Local,
                                                FWorldTransform2_5DComponent& World,
                                                FSpatialBoundsComponent& Bounds)
        {
            if (H.Depth != TargetDepth)
            {
                return;
            }
            if (TargetDepth == 0 || !H.Parent.IsValid() || !Registry->IsAlive(H.Parent))
            {
                World.Absolute = Local.Value;
            }
            else if (const auto* ParentW = Registry->GetComponent<FWorldTransform2_5DComponent>(H.Parent))
            {
                World.Absolute = TSpaceTraits<ESpaceDimType::Space2_5D>::ComposeTransform(ParentW->Absolute, Local.Value);
            }
            else
            {
                World.Absolute = Local.Value;
            }
            World.RelativePosition   = Origin.ToRelativeFloat(World.Absolute.ToAbsolute3d());
            Bounds.RelativeWorldAabb = MakeBoundsFromCenterExtent(World.RelativePosition, Bounds.LocalHalfExtents);
        };

        if (Tasks != nullptr)
        {
            (void)Registry->Query().ScheduleParallel(*Tasks, "Scene.Transform2_5D", Body);
            Tasks->Wait();
        }
        else
        {
            Registry->Query().ForEach(Body);
        }
    };

    const auto RunLevel3D = [&](std::uint32_t TargetDepth)
    {
        auto Body = [this, TargetDepth, Origin](const FHierarchyComponent& H,
                                                const FLocalTransform3DComponent& Local,
                                                FWorldTransform3DComponent& World,
                                                FSpatialBoundsComponent& Bounds)
        {
            if (H.Depth != TargetDepth)
            {
                return;
            }
            if (TargetDepth == 0 || !H.Parent.IsValid() || !Registry->IsAlive(H.Parent))
            {
                World.Absolute = Local.Value;
            }
            else if (const auto* ParentW = Registry->GetComponent<FWorldTransform3DComponent>(H.Parent))
            {
                World.Absolute = TSpaceTraits<ESpaceDimType::Space3D>::ComposeTransform(ParentW->Absolute, Local.Value);
            }
            else
            {
                World.Absolute = Local.Value;
            }
            World.RelativePosition   = Origin.ToRelativeFloat(World.Absolute.Position);
            Bounds.RelativeWorldAabb = MakeBoundsFromCenterExtent(World.RelativePosition, Bounds.LocalHalfExtents);
        };

        if (Tasks != nullptr)
        {
            (void)Registry->Query().ScheduleParallel(*Tasks, "Scene.Transform3D", Body);
            Tasks->Wait();
        }
        else
        {
            Registry->Query().ForEach(Body);
        }
    };

    for (std::uint32_t Depth = 0; Depth <= MaxDepth; ++Depth)
    {
        switch (Desc.Dimension)
        {
        case ESpaceDimType::Space2D:   RunLevel2D(Depth);   break;
        case ESpaceDimType::Space2_5D: RunLevel2_5D(Depth); break;
        case ESpaceDimType::Space3D:   RunLevel3D(Depth);   break;
        }
    }
}

void CSceneWorld::SyncSpatialBounds()
{
    if (SpatialTree == nullptr)
    {
        return;
    }

    Registry->Query()
        .WithChanged<FSpatialBoundsComponent>(LastSpatialSyncFrame)
        .ForEach([&](FEntity Entity, FSpatialBoundsComponent& Bounds)
        {
            if (!Bounds.RelativeWorldAabb.IsValid())
            {
                return;
            }
            if (Bounds.SpatialProxyId == KSpatialInvalidHandle)
            {
                Bounds.SpatialProxyId = SpatialTree->Insert(Bounds.RelativeWorldAabb, PackEntityKey(Entity));
            }
            else
            {
                (void)SpatialTree->Update(Bounds.SpatialProxyId, Bounds.RelativeWorldAabb);
            }
        });

    LastSpatialSyncFrame = Registry->GetWriteVersion();
}

void CSceneWorld::StepFrame(std::uint64_t FrameNumber, const FVec3d& FocusWorldPos,
    std::span<const FStreamingSourceDesc> Sources,
    const FSceneFrameBudgets& Budgets,
    FTaskSystem* Tasks)
{
    LastFrameNumber = FrameNumber;
    Registry->BeginFrame(FrameNumber);

    if (Partition != nullptr)
    {
        Partition->UpdateWorldOrigin(FocusWorldPos);
        ApplyOriginRebaseEvents();
        (void)PumpAsyncCellLoads();
        Partition->SetStreamingSources(Sources);
        (void)Partition->UpdateStreaming(Budgets.MaxLoadsPerFrame,
            Budgets.MaxActivationsPerFrame, Budgets.MaxUnloadsPerFrame);
    }

    PropagateTransforms(Tasks);
    SyncSpatialBounds();
}

void CSceneWorld::ExtractSnapshotInBox(const FAabb3& RelativeQueryBox,
    std::vector<FSceneRenderableSnapshotItem>& OutItems) const
{
    OutItems.clear();
    if (SpatialTree == nullptr)
    {
        return;
    }

    std::vector<std::uint64_t> Hits;
    SpatialTree->QueryAabb(RelativeQueryBox, Hits);
    OutItems.reserve(Hits.size());

    for (const std::uint64_t Packed : Hits)
    {
        const FEntity Entity = UnpackEntityKey(Packed);
        if (!Registry->IsAlive(Entity))
        {
            continue;
        }
        FSceneRenderableSnapshotItem Item{};
        Item.Entity = Entity;
        if (const auto* G = Registry->GetComponent<FEntityGuidComponent>(Entity))
        {
            Item.Guid = G->Guid;
        }
        if (const auto* B = Registry->GetComponent<FSpatialBoundsComponent>(Entity))
        {
            Item.RelativeWorldAabb = B->RelativeWorldAabb;
        }

        if (Desc.Dimension == ESpaceDimType::Space2D)
        {
            if (const auto* W = Registry->GetComponent<FWorldTransform2DComponent>(Entity))
            {
                Item.RelativePosition = { W->RelativePosition.X, W->RelativePosition.Y, 0.0f };
                Item.Rotation         = FQuat::FromAxisAngle({ 0.0f, 0.0f, 1.0f }, W->Absolute.RotationRad);
                Item.Scale            = { W->Absolute.Scale.X, W->Absolute.Scale.Y, 1.0f };
                Item.SortingLayer     = W->Absolute.SortingLayer;
                Item.OrderInLayer     = W->Absolute.OrderInLayer;
            }
        }
        else if (Desc.Dimension == ESpaceDimType::Space2_5D)
        {
            if (const auto* W = Registry->GetComponent<FWorldTransform2_5DComponent>(Entity))
            {
                Item.RelativePosition = W->RelativePosition;
                Item.Rotation         = FQuat::FromAxisAngle({ 0.0f, 0.0f, 1.0f }, W->Absolute.YawRad);
                Item.Scale            = W->Absolute.Scale;
                Item.SortingLayer     = W->Absolute.FloorLayer;
                Item.OrderInLayer     = W->Absolute.SortOrder;
            }
        }
        else
        {
            if (const auto* W = Registry->GetComponent<FWorldTransform3DComponent>(Entity))
            {
                Item.RelativePosition = W->RelativePosition;
                Item.Rotation         = W->Absolute.Rotation;
                Item.Scale            = W->Absolute.Scale;
            }
        }

        OutItems.push_back(Item);
    }

    if (Desc.Dimension == ESpaceDimType::Space2D || Desc.Dimension == ESpaceDimType::Space2_5D)
    {
        std::stable_sort(OutItems.begin(), OutItems.end(),
            [](const FSceneRenderableSnapshotItem& A, const FSceneRenderableSnapshotItem& B) noexcept
            {
                if (A.SortingLayer != B.SortingLayer) { return A.SortingLayer < B.SortingLayer; }
                return A.OrderInLayer < B.OrderInLayer;
            });
    }
}

FSceneWorldStats CSceneWorld::GetStats() const noexcept
{
    FSceneWorldStats S{};
    S.FrameNumber         = LastFrameNumber;
    S.LiveEntityCount     = Registry->GetEntityCount();
    S.TrackedGuidCount    = GuidToEntity.size();
    S.PendingAsyncLoads   = InFlightLoads.load(std::memory_order_acquire);
    S.SavedCellDeltaCount = CellDeltas.size();
    S.RebaseEventsApplied = RebaseEventsApplied;

    for (const auto& [Key, Binding] : CellBindings)
    {
        if (Binding.bMaterialized) { ++S.LoadedCellCount; }
        if (Binding.bActive)
        {
            ++S.ActiveCellCount;
            S.ActiveClusterCount += Binding.Clusters.size();
        }
    }
    return S;
}

} // namespace Maho::SceneDetail
