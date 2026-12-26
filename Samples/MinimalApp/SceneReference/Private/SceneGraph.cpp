// Copyright (c) 2026 Maho Engine contributors.
#include "SceneGraph.h"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace Maho::SceneDetail
{
namespace
{

[[nodiscard]] FVec3 SanitizeHalfExtents(const FVec3& In) noexcept
{
    return FVec3{
        std::isfinite(In.X) ? std::abs(In.X) : 0.5f,
        std::isfinite(In.Y) ? std::abs(In.Y) : 0.5f,
        std::isfinite(In.Z) ? std::abs(In.Z) : 0.5f
    };
}

} // namespace

CSceneGraph::CSceneGraph(IECSRegistry& InRegistry, const FSceneGraphDesc& InDesc)
    : Registry(&InRegistry)
    , Desc(InDesc)
    , LifecycleCursor(InRegistry.GetLifecycleEventSequence())
{
    (void)Registry->RegisterComponent<FEntityGuidComponent>();
    (void)Registry->RegisterComponent<FHierarchyComponent>();
    (void)Registry->RegisterComponent<FSceneBoundsComponent>();
    (void)Registry->RegisterComponent<FRenderSortComponent>();

    switch (Desc.Dimension)
    {
    case ESpaceDimType::Space2D:
        (void)Registry->RegisterComponent<FLocalTransform2DComponent>();
        (void)Registry->RegisterComponent<FWorldTransform2DComponent>();
        break;
    case ESpaceDimType::Space2_5D:
        (void)Registry->RegisterComponent<FLocalTransform2_5DComponent>();
        (void)Registry->RegisterComponent<FWorldTransform2_5DComponent>();
        break;
    case ESpaceDimType::Space3D:
        (void)Registry->RegisterComponent<FLocalTransform3DComponent>();
        (void)Registry->RegisterComponent<FWorldTransform3DComponent>();
        break;
    }
}

FEntity CSceneGraph::SpawnNode2D(const FEntityGuid& Guid, const FTransform2D& Local,
    const FVec2& HalfExtents, FChunkGroupId ChunkGroup)
{
    if (Desc.Dimension != ESpaceDimType::Space2D)
    {
        return KInvalidEntity;
    }
    if (Guid.IsValid() && FindEntityByGuid(Guid).IsValid())
    {
        return KInvalidEntity;
    }

    const FWorldOriginState* OriginPtr = Registry->GetSingleton<FWorldOriginState>();
    const FWorldOriginState  Origin    = (OriginPtr != nullptr) ? *OriginPtr : FWorldOriginState{};

    FWorldTransform2DComponent World{};
    World.Absolute         = Local;
    World.RelativePosition = Origin.ToRelativeFloat2D(Local.Position);

    FSceneBoundsComponent Bounds{};
    Bounds.LocalHalfExtents  = SanitizeHalfExtents({ HalfExtents.X, HalfExtents.Y, 0.0f });
    Bounds.RelativeWorldAabb = TSpaceTraits<ESpaceDimType::Space2D>::ComputeRelativeWorldAabb(
        World.Absolute, World.RelativePosition, Bounds.LocalHalfExtents);

    const FEntity Entity = Registry->CreateEntityInPartition(
        ChunkGroup,
        FEntityGuidComponent{ Guid },
        FHierarchyComponent{},
        FLocalTransform2DComponent{ Local },
        World,
        Bounds);

    if (Entity.IsValid() && Guid.IsValid())
    {
        GuidToEntity[Guid]   = Entity;
        EntityToGuid[Entity] = Guid;
    }
    return Entity;
}

FEntity CSceneGraph::SpawnNode2_5D(const FEntityGuid& Guid, const FTransform2_5D& Local,
    const FVec3& HalfExtents, FChunkGroupId ChunkGroup)
{
    if (Desc.Dimension != ESpaceDimType::Space2_5D)
    {
        return KInvalidEntity;
    }
    if (Guid.IsValid() && FindEntityByGuid(Guid).IsValid())
    {
        return KInvalidEntity;
    }

    const FWorldOriginState* OriginPtr = Registry->GetSingleton<FWorldOriginState>();
    const FWorldOriginState  Origin    = (OriginPtr != nullptr) ? *OriginPtr : FWorldOriginState{};

    FWorldTransform2_5DComponent World{};
    World.Absolute         = Local;
    World.RelativePosition = Origin.ToRelativeFloat(Local.ToAbsolute3d());

    FSceneBoundsComponent Bounds{};
    Bounds.LocalHalfExtents  = SanitizeHalfExtents(HalfExtents);
    Bounds.RelativeWorldAabb = TSpaceTraits<ESpaceDimType::Space2_5D>::ComputeRelativeWorldAabb(
        World.Absolute, World.RelativePosition, Bounds.LocalHalfExtents);

    const FEntity Entity = Registry->CreateEntityInPartition(
        ChunkGroup,
        FEntityGuidComponent{ Guid },
        FHierarchyComponent{},
        FLocalTransform2_5DComponent{ Local },
        World,
        Bounds);

    if (Entity.IsValid() && Guid.IsValid())
    {
        GuidToEntity[Guid]   = Entity;
        EntityToGuid[Entity] = Guid;
    }
    return Entity;
}

FEntity CSceneGraph::SpawnNode3D(const FEntityGuid& Guid, const FTransform3D& Local,
    const FVec3& HalfExtents, FChunkGroupId ChunkGroup)
{
    if (Desc.Dimension != ESpaceDimType::Space3D)
    {
        return KInvalidEntity;
    }
    if (Guid.IsValid() && FindEntityByGuid(Guid).IsValid())
    {
        return KInvalidEntity;
    }

    const FWorldOriginState* OriginPtr = Registry->GetSingleton<FWorldOriginState>();
    const FWorldOriginState  Origin    = (OriginPtr != nullptr) ? *OriginPtr : FWorldOriginState{};

    FWorldTransform3DComponent World{};
    World.Absolute         = Local;
    World.RelativePosition = Origin.ToRelativeFloat(Local.Position);

    FSceneBoundsComponent Bounds{};
    Bounds.LocalHalfExtents  = SanitizeHalfExtents(HalfExtents);
    Bounds.RelativeWorldAabb = TSpaceTraits<ESpaceDimType::Space3D>::ComputeRelativeWorldAabb(
        World.Absolute, World.RelativePosition, Bounds.LocalHalfExtents);

    const FEntity Entity = Registry->CreateEntityInPartition(
        ChunkGroup,
        FEntityGuidComponent{ Guid },
        FHierarchyComponent{},
        FLocalTransform3DComponent{ Local },
        World,
        Bounds);

    if (Entity.IsValid() && Guid.IsValid())
    {
        GuidToEntity[Guid]   = Entity;
        EntityToGuid[Entity] = Guid;
    }
    return Entity;
}

bool CSceneGraph::TrackExistingEntity(FEntity Entity, const FEntityGuid& Guid)
{
    if (!Registry->IsAlive(Entity))
    {
        return false;
    }
    FEntityGuid EffectiveGuid = Guid;
    if (!EffectiveGuid.IsValid())
    {
        if (const auto* Existing = Registry->GetComponentConst<FEntityGuidComponent>(Entity))
        {
            EffectiveGuid = Existing->Guid;
        }
    }
    if (EffectiveGuid.IsValid())
    {
        const FEntity Prev = FindEntityByGuid(EffectiveGuid);
        if (Prev.IsValid() && Prev != Entity)
        {
            return false;
        }
        GuidToEntity[EffectiveGuid] = Entity;
        EntityToGuid[Entity]        = EffectiveGuid;
        if (!Registry->HasComponent<FEntityGuidComponent>(Entity))
        {
            (void)Registry->AddComponent(Entity, FEntityGuidComponent{ EffectiveGuid });
        }
    }
    if (!Registry->HasComponent<FHierarchyComponent>(Entity))
    {
        (void)Registry->AddComponent(Entity, FHierarchyComponent{});
    }
    return true;
}

void CSceneGraph::RemoveFromParentChildren(FEntity Child, FEntity OldParent)
{
    if (!OldParent.IsValid()) { return; }
    auto It = ChildrenByParent.find(OldParent);
    if (It == ChildrenByParent.end()) { return; }
    auto& Vec = It->second;
    Vec.erase(std::remove(Vec.begin(), Vec.end(), Child), Vec.end());
    if (Vec.empty())
    {
        ChildrenByParent.erase(It);
    }
}

void CSceneGraph::UpdateSubtreeDepths(FEntity Root, std::uint32_t NewRootDepth)
{
    struct FEntry { FEntity Node; std::uint32_t Depth; };
    std::vector<FEntry> Stack;
    Stack.push_back({ Root, NewRootDepth });

    while (!Stack.empty())
    {
        const FEntry Cur = Stack.back();
        Stack.pop_back();
        if (auto* H = Registry->GetComponent<FHierarchyComponent>(Cur.Node))
        {
            H->Depth = Cur.Depth;
        }
        auto It = ChildrenByParent.find(Cur.Node);
        if (It != ChildrenByParent.end())
        {
            for (const FEntity Child : It->second)
            {
                if (Registry->IsAlive(Child) && Cur.Depth + 1u <= KMaxHierarchyDepth)
                {
                    Stack.push_back({ Child, Cur.Depth + 1u });
                }
            }
        }
    }
}

void CSceneGraph::CollectSubtreePostOrder(FEntity Root, std::vector<FEntity>& OutOrder) const
{
    std::vector<FEntity> Stack{ Root };
    while (!Stack.empty())
    {
        const FEntity Cur = Stack.back();
        Stack.pop_back();
        OutOrder.push_back(Cur);
        const auto It = ChildrenByParent.find(Cur);
        if (It != ChildrenByParent.end())
        {
            for (const FEntity Child : It->second)
            {
                Stack.push_back(Child);
            }
        }
    }
    std::reverse(OutOrder.begin(), OutOrder.end());
}

void CSceneGraph::PruneEntityFromIndexes(FEntity Entity)
{
    auto GIt = EntityToGuid.find(Entity);
    if (GIt != EntityToGuid.end())
    {
        const auto RevIt = GuidToEntity.find(GIt->second);
        if (RevIt != GuidToEntity.end() && RevIt->second == Entity)
        {
            GuidToEntity.erase(RevIt);
        }
        EntityToGuid.erase(GIt);
    }

    // Detach any surviving children of this dead entity.
    auto CIt = ChildrenByParent.find(Entity);
    if (CIt != ChildrenByParent.end())
    {
        std::vector<FEntity> Orphans = std::move(CIt->second);
        ChildrenByParent.erase(CIt);
        for (const FEntity Child : Orphans)
        {
            if (Registry->IsAlive(Child))
            {
                if (auto* ChH = Registry->GetComponent<FHierarchyComponent>(Child))
                {
                    ChH->Parent = KInvalidEntity;
                }
                UpdateSubtreeDepths(Child, 0u);
            }
        }
    }
}

bool CSceneGraph::DestroyNode(FEntity Entity)
{
    (void)ReconcileDeletedEntities();
    if (!Registry->IsAlive(Entity))
    {
        return false;
    }

    if (Desc.ParentDestroyPolicy == EParentDestroyPolicy::DestroySubtree)
    {
        std::vector<FEntity> ToDestroy;
        CollectSubtreePostOrder(Entity, ToDestroy);

        // Detach root from its parent first.
        if (const auto* RootH = Registry->GetComponentConst<FHierarchyComponent>(Entity))
        {
            RemoveFromParentChildren(Entity, RootH->Parent);
        }

        for (const FEntity Node : ToDestroy)
        {
            ChildrenByParent.erase(Node);
            PruneEntityFromIndexes(Node);
            (void)Registry->DestroyEntity(Node);
        }
        (void)ReconcileDeletedEntities();
        return true;
    }

    // DetachChildren policy.
    if (const auto* H = Registry->GetComponentConst<FHierarchyComponent>(Entity))
    {
        RemoveFromParentChildren(Entity, H->Parent);
    }
    PruneEntityFromIndexes(Entity);
    const bool bOk = Registry->DestroyEntity(Entity);
    (void)ReconcileDeletedEntities();
    return bOk;
}

std::size_t CSceneGraph::ReconcileDeletedEntities()
{
    std::vector<FEcsLifecycleEvent> Events;
    bool bOverflowed = false;
    (void)Registry->ReadLifecycleEvents(LifecycleCursor, Events, nullptr, &bOverflowed);

    std::size_t Pruned = 0;
    if (bOverflowed)
    {
        // Full rescan fallback when tombstone ring wrapped.
        for (auto It = EntityToGuid.begin(); It != EntityToGuid.end(); )
        {
            if (!Registry->IsAlive(It->first))
            {
                // Advance before pruning this entry. As in the event path, detach surviving
                // children and keep a GUID that already belongs to a replacement entity.
                const FEntity Dead = It->first;
                ++It;
                PruneEntityFromIndexes(Dead);
                ++Pruned;
            }
            else
            {
                ++It;
            }
        }
        for (auto It = ChildrenByParent.begin(); It != ChildrenByParent.end(); )
        {
            if (!Registry->IsAlive(It->first))
            {
                for (const FEntity Child : It->second)
                {
                    if (Registry->IsAlive(Child))
                    {
                        if (auto* ChH = Registry->GetComponent<FHierarchyComponent>(Child))
                        {
                            ChH->Parent = KInvalidEntity;
                        }
                        UpdateSubtreeDepths(Child, 0u);
                    }
                }
                It = ChildrenByParent.erase(It);
                ++Pruned;
            }
            else
            {
                auto& Vec = It->second;
                Vec.erase(std::remove_if(Vec.begin(), Vec.end(),
                    [this](FEntity C) { return !Registry->IsAlive(C); }), Vec.end());
                if (Vec.empty()) { It = ChildrenByParent.erase(It); }
                else             { ++It; }
            }
        }
        return Pruned;
    }

    for (const FEcsLifecycleEvent& Ev : Events)
    {
        if (Ev.EventType == EEcsLifecycleEventType::EntityDestroyed)
        {
            // Clean from parent adjacency if still present.
            for (auto It = ChildrenByParent.begin(); It != ChildrenByParent.end(); )
            {
                auto& Vec = It->second;
                Vec.erase(std::remove(Vec.begin(), Vec.end(), Ev.Entity), Vec.end());
                if (Vec.empty()) { It = ChildrenByParent.erase(It); }
                else             { ++It; }
            }
            PruneEntityFromIndexes(Ev.Entity);
            ++Pruned;
        }
    }
    return Pruned;
}

FEntity CSceneGraph::FindEntityByGuid(const FEntityGuid& Guid) const noexcept
{
    if (!Guid.IsValid()) { return KInvalidEntity; }
    const auto It = GuidToEntity.find(Guid);
    if (It == GuidToEntity.end() || !Registry->IsAlive(It->second))
    {
        return KInvalidEntity;
    }
    return It->second;
}

bool CSceneGraph::SetParent(FEntity Child, FEntity Parent)
{
    (void)ReconcileDeletedEntities();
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
        RemoveFromParentChildren(Child, ChildH->Parent);
        ChildH->Parent = KInvalidEntity;
        UpdateSubtreeDepths(Child, 0u);
        return true;
    }

    if (Child == Parent || !Registry->IsAlive(Parent))
    {
        return false;
    }

    // Cycle check + depth computation along ancestor chain.
    std::uint32_t NewDepth = 1;
    FEntity Cursor = Parent;
    while (Cursor.IsValid())
    {
        if (Cursor == Child || NewDepth > KMaxHierarchyDepth)
        {
            return false;
        }
        const auto* H = Registry->GetComponentConst<FHierarchyComponent>(Cursor);
        if (H == nullptr || !H->Parent.IsValid())
        {
            break;
        }
        Cursor = H->Parent;
        ++NewDepth;
    }

    // Compute subtree height of Child to ensure total depth stays within KMaxHierarchyDepth.
    std::uint32_t MaxSubtreeOffset = 0;
    {
        struct FItem { FEntity N; std::uint32_t Offset; };
        std::vector<FItem> Stack{ { Child, 0u } };
        while (!Stack.empty())
        {
            const FItem Cur = Stack.back();
            Stack.pop_back();
            MaxSubtreeOffset = std::max(MaxSubtreeOffset, Cur.Offset);
            const auto It = ChildrenByParent.find(Cur.N);
            if (It != ChildrenByParent.end())
            {
                for (const FEntity C : It->second)
                {
                    if (Registry->IsAlive(C))
                    {
                        Stack.push_back({ C, Cur.Offset + 1u });
                    }
                }
            }
        }
    }
    if (NewDepth + MaxSubtreeOffset > KMaxHierarchyDepth)
    {
        return false;
    }

    if (ChildH->Parent != Parent)
    {
        RemoveFromParentChildren(Child, ChildH->Parent);
        ChildH->Parent = Parent;
        auto& Siblings = ChildrenByParent[Parent];
        if (std::find(Siblings.begin(), Siblings.end(), Child) == Siblings.end())
        {
            Siblings.push_back(Child);
        }
    }

    UpdateSubtreeDepths(Child, NewDepth);
    return true;
}

FEntity CSceneGraph::GetParent(FEntity Entity) const noexcept
{
    const auto* H = Registry->GetComponentConst<FHierarchyComponent>(Entity);
    if (H == nullptr || !H->Parent.IsValid() || !Registry->IsAlive(H->Parent))
    {
        return KInvalidEntity;
    }
    return H->Parent;
}

void CSceneGraph::GetChildren(FEntity Parent, std::vector<FEntity>& OutChildren) const
{
    OutChildren.clear();
    const auto It = ChildrenByParent.find(Parent);
    if (It == ChildrenByParent.end()) { return; }
    OutChildren.reserve(It->second.size());
    for (const FEntity C : It->second)
    {
        if (Registry->IsAlive(C))
        {
            OutChildren.push_back(C);
        }
    }
}

template <ESpaceDimType Dim>
void CSceneGraph::PropagateDimension(const FWorldOriginState& Origin, FTaskSystem* Tasks)
{
    using FLocalComp = TLocalTransformComponent<Dim>;
    using FWorldComp = TWorldTransformComponent<Dim>;

    std::uint32_t MaxDepth = 0;
    Registry->Query().ForEach([&](const FHierarchyComponent& H)
    {
        if (H.Depth > MaxDepth) { MaxDepth = H.Depth; }
    });
    CachedMaxDepth = MaxDepth;

    std::atomic<std::uint64_t> UpdatedCount{ 0 };
    const IECSRegistry* const ConstReg = Registry;

    for (std::uint32_t Depth = 0; Depth <= MaxDepth; ++Depth)
    {
        auto Body = [ConstReg, Depth, Origin, &UpdatedCount](
            const FHierarchyComponent& H,
            const FLocalComp& Local,
            FWorldComp& World,
            FSceneBoundsComponent& Bounds)
        {
            if (H.Depth != Depth)
            {
                return;
            }
            if (Depth == 0 || !H.Parent.IsValid() || !ConstReg->IsAlive(H.Parent))
            {
                World.Absolute = Local.Value;
            }
            else if (const auto* ParentW = ConstReg->GetComponentConst<FWorldComp>(H.Parent))
            {
                World.Absolute = TSpaceTraits<Dim>::ComposeTransform(ParentW->Absolute, Local.Value);
            }
            else
            {
                World.Absolute = Local.Value;
            }

            if constexpr (Dim == ESpaceDimType::Space2D)
            {
                World.RelativePosition = Origin.ToRelativeFloat2D(World.Absolute.Position);
            }
            else if constexpr (Dim == ESpaceDimType::Space2_5D)
            {
                World.RelativePosition = Origin.ToRelativeFloat(World.Absolute.ToAbsolute3d());
            }
            else
            {
                World.RelativePosition = Origin.ToRelativeFloat(World.Absolute.Position);
            }

            Bounds.RelativeWorldAabb = TSpaceTraits<Dim>::ComputeRelativeWorldAabb(
                World.Absolute, World.RelativePosition, Bounds.LocalHalfExtents);
            UpdatedCount.fetch_add(1u, std::memory_order_relaxed);
        };

        if (Tasks != nullptr)
        {
            (void)Registry->Query().ScheduleParallel(*Tasks, "Scene.PropagateTransforms", Body);
            Tasks->Wait();
        }
        else
        {
            Registry->Query().ForEach(Body);
        }
    }

    LastUpdatedNodeCount = UpdatedCount.load(std::memory_order_relaxed);
    ++PropagationCount;
}

void CSceneGraph::PropagateTransforms(const FWorldOriginState& Origin, FTaskSystem* Tasks)
{
    (void)ReconcileDeletedEntities();
    switch (Desc.Dimension)
    {
    case ESpaceDimType::Space2D:   PropagateDimension<ESpaceDimType::Space2D>(Origin, Tasks);   break;
    case ESpaceDimType::Space2_5D: PropagateDimension<ESpaceDimType::Space2_5D>(Origin, Tasks); break;
    case ESpaceDimType::Space3D:   PropagateDimension<ESpaceDimType::Space3D>(Origin, Tasks);   break;
    }
}

void CSceneGraph::PropagateTransforms(FTaskSystem* Tasks)
{
    const FWorldOriginState* OriginPtr = Registry->GetSingleton<FWorldOriginState>();
    const FWorldOriginState  Origin    = (OriginPtr != nullptr) ? *OriginPtr : FWorldOriginState{};
    PropagateTransforms(Origin, Tasks);
}

void CSceneGraph::FillSnapshotItem(FEntity Entity, FSceneSnapshotItem& OutItem) const noexcept
{
    OutItem        = {};
    OutItem.Entity = Entity;

    if (const auto* G = Registry->GetComponentConst<FEntityGuidComponent>(Entity))
    {
        OutItem.Guid = G->Guid;
    }
    if (const auto* B = Registry->GetComponentConst<FSceneBoundsComponent>(Entity))
    {
        OutItem.RelativeWorldAabb = B->RelativeWorldAabb;
    }
    if (const auto* Sort = Registry->GetComponentConst<FRenderSortComponent>(Entity))
    {
        OutItem.SortingLayer = Sort->SortingLayer;
        OutItem.OrderInLayer = Sort->OrderInLayer;
    }

    switch (Desc.Dimension)
    {
    case ESpaceDimType::Space2D:
        if (const auto* W = Registry->GetComponentConst<FWorldTransform2DComponent>(Entity))
        {
            OutItem.RelativePosition = { W->RelativePosition.X, W->RelativePosition.Y, 0.0f };
            OutItem.Rotation         = FQuat::FromAxisAngle({ 0.0f, 0.0f, 1.0f }, W->Absolute.RotationRad);
            OutItem.Scale            = { W->Absolute.Scale.X, W->Absolute.Scale.Y, 1.0f };
        }
        break;
    case ESpaceDimType::Space2_5D:
        if (const auto* W = Registry->GetComponentConst<FWorldTransform2_5DComponent>(Entity))
        {
            OutItem.RelativePosition = W->RelativePosition;
            OutItem.Rotation         = FQuat::FromAxisAngle({ 0.0f, 0.0f, 1.0f }, W->Absolute.YawRad);
            OutItem.Scale            = W->Absolute.Scale;
            if (!Registry->HasComponent<FRenderSortComponent>(Entity))
            {
                OutItem.SortingLayer = W->Absolute.FloorLayer;
            }
        }
        break;
    case ESpaceDimType::Space3D:
        if (const auto* W = Registry->GetComponentConst<FWorldTransform3DComponent>(Entity))
        {
            OutItem.RelativePosition = W->RelativePosition;
            OutItem.Rotation         = W->Absolute.Rotation;
            OutItem.Scale            = W->Absolute.Scale;
        }
        break;
    }
}

void CSceneGraph::ExtractSnapshotInBox(const FAabb3& RelativeQueryBox,
    std::vector<FSceneSnapshotItem>& OutItems) const
{
    OutItems.clear();
    if (!RelativeQueryBox.IsValid())
    {
        return;
    }

    const IECSRegistry& ConstReg = *Registry;
    ConstReg.Query().ForEach([&](FEntity Entity, const FSceneBoundsComponent& Bounds)
    {
        if (!Bounds.RelativeWorldAabb.IsValid()) { return; }
        bool bHit = false;
        if (Desc.Dimension == ESpaceDimType::Space2D)
        {
            const FAabb2 Q2{ RelativeQueryBox.Min.XY(), RelativeQueryBox.Max.XY() };
            const FAabb2 B2{ Bounds.RelativeWorldAabb.Min.XY(), Bounds.RelativeWorldAabb.Max.XY() };
            bHit = Q2.Intersects(B2);
        }
        else
        {
            bHit = RelativeQueryBox.Intersects(Bounds.RelativeWorldAabb);
        }
        if (bHit)
        {
            FSceneSnapshotItem Item{};
            FillSnapshotItem(Entity, Item);
            OutItems.push_back(Item);
        }
    });

    std::sort(OutItems.begin(), OutItems.end(),
        [](const FSceneSnapshotItem& A, const FSceneSnapshotItem& B) noexcept
        {
            return A.Entity < B.Entity;
        });
}

void CSceneGraph::ExtractSnapshotForEntities(std::span<const FEntity> Candidates,
    std::vector<FSceneSnapshotItem>& OutItems) const
{
    OutItems.clear();
    OutItems.reserve(Candidates.size());
    for (const FEntity E : Candidates)
    {
        if (!Registry->IsAlive(E)) { continue; }
        const FChunkGroupId Group = Registry->GetEntityPartitionGroup(E);
        if (!Registry->IsPartitionGroupActive(Group)) { continue; }
        FSceneSnapshotItem Item{};
        FillSnapshotItem(E, Item);
        OutItems.push_back(Item);
    }
    std::sort(OutItems.begin(), OutItems.end(),
        [](const FSceneSnapshotItem& A, const FSceneSnapshotItem& B) noexcept
        {
            return A.Entity < B.Entity;
        });
}

FSceneGraphStats CSceneGraph::GetStats() const noexcept
{
    FSceneGraphStats Stats{};
    Stats.TrackedNodeCount     = Registry->Query().WithAll<FHierarchyComponent>().Count();
    Stats.TrackedGuidCount     = GuidToEntity.size();
    Stats.MaxHierarchyDepth    = CachedMaxDepth;
    Stats.PropagationCount     = PropagationCount;
    Stats.LastUpdatedNodeCount = LastUpdatedNodeCount;
    return Stats;
}

} // namespace Maho::SceneDetail
