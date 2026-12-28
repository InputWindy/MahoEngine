// Copyright (c) 2026 Maho Engine contributors.
#include <SceneFeature/SceneFeature.h>
#include <Core/Diagnostics/Fatal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <utility>
#include <unordered_set>

namespace Maho
{
namespace
{
template <ESpaceDimType Dim>
void SetWorld(TWorldTransformComponent<Dim>& World, const typename TSpaceTraits<Dim>::FTransform& Local,
    const TWorldTransformComponent<Dim>* Parent, const FWorldOriginState& Origin) noexcept
{
    World.Absolute = Parent ? TSpaceTraits<Dim>::ComposeTransform(Parent->Absolute, Local) : Local;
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
}

template <CComponent T>
bool Changed(const IECSRegistry& Registry, std::uint64_t Version)
{
    return Registry.Query().WithInactive().WithChangedSinceVersion<T>(Version).ChunkCount() != 0;
}

void SortSnapshot(std::vector<FSceneSnapshotItem>& Items)
{
    std::sort(Items.begin(), Items.end(), [](const auto& A, const auto& B) { return A.Entity < B.Entity; });
}
} // namespace

template <ESpaceDimType Dim>
bool TSceneFeature<Dim>::OpenBackends(const FGameplayContext& Context)
{
    const auto& Services = *Context.Services;
    const std::string Name(Context.WorldName);
    if (Desc.bSpatialIndex)
    {
        SpatialService = Services.Acquire<ISpatialAccelService>();
        if (!SpatialService) { return false; }
        const auto Label = Name + ".Spatial";
        FSpatialIndexDesc Options{Dim, Desc.SpatialInitialCapacity, Desc.SpatialLooseMargin, Desc.SpatialLookAhead, Label};
        Index = SpatialService->CreateIndex(Options);
        if (!Index) { return false; }
    }
    if (Desc.bWorldPartition)
    {
        PartitionService = Services.Acquire<IWorldPartitionFactory>();
        if (!PartitionService) { return false; }
        Partition = PartitionService->CreateSession(Name + ".Partition");
        if (!Partition) { return false; }
        Async = Services.Acquire<IAsyncRuntime>();
        Streaming = std::make_unique<FPartitionStreamingBridge>();
        if (!Streaming->Initialize(*Context.Registry, *Partition, static_cast<bool>(Async), Desc.CompletionBudget)) { return false; }
    }
    if (Desc.bEditingLeases)
    {
        EditingService = Services.Acquire<ISpatialLeaseService>();
        if (!EditingService) { return false; }
        Editing = EditingService->CreateSession(Name + ".Lease");
        if (!Editing) { return false; }
    }
    Tracker = {};
    Tracker.Configure(Desc.OriginPolicy, FSpace::DefaultRebaseAxes, Desc.LwcTileSize,
        Desc.LwcRebaseThreshold, Desc.LwcSnapCellSize);
    Tracker.Update(Context.Origin);
    OriginCursor = Tracker.GetLatestEventSequence();
    return Context.Registry->SetSingleton(Tracker.GetState());
}

template <ESpaceDimType Dim>
void TSceneFeature<Dim>::CloseBackends() noexcept
{
    // Stop callbacks and release captures before destroying the services they can access.
    Streaming.reset();
    Async.Reset();
    // An alternative backend must not prevent the remaining providers from being released.
    const auto Close = [](auto& Object, auto Destroy, const char* Message) noexcept
    {
        if (!Object) { return; }
        auto* Owned = std::exchange(Object, nullptr);
        try { if (Destroy(Owned)) { return; } }
        catch (...) {}
        ReportError(Message);
    };
    Close(Editing, [this](auto* P) { return EditingService->DestroySession(P); }, "Scene lease teardown failed");
    EditingService.Reset();
    Close(Partition, [this](auto* P) { return PartitionService->DestroySession(P); }, "Scene partition teardown failed");
    PartitionService.Reset();
    Spatial.Unbind();
    Close(Index, [this](auto* P) { return SpatialService->DestroyIndex(P); }, "Scene index teardown failed");
    SpatialService.Reset();
}

template <ESpaceDimType Dim>
bool TSceneFeature<Dim>::ResolveOrigin(const FVec3d& Focus, FGameplayOriginUpdate& Update)
{
    Tracker.Update(Focus);
    const auto Latest = Tracker.GetLatestEventSequence();
    Update.Position = Tracker.GetState().Origin;
    Update.bChanged = Latest != OriginCursor;
    Update.bOverflowed = Latest < OriginCursor || Latest - OriginCursor > Tracker.GetStoredEventCount();
    OriginCursor = Latest;
    return true;
}

template <ESpaceDimType Dim>
bool TSceneFeature<Dim>::OnOriginShift(const FVec3d& Delta)
{
    return !Index || Index->ShiftOrigin(Delta);
}

template <ESpaceDimType Dim>
void TSceneFeature<Dim>::OnBeginFrame(const FGameplayTickContext& Context)
{
    // Materializers and unload callbacks may relocate any archetype, including
    // components unrelated to the scene. Complete outstanding column accesses first.
    if (Streaming && !Context.SynchronizeAll()) { Context.Fail(); return; }
    // The sole writer can compare with other readers in flight. Fence only
    // when replacing their value, including a policy edit without a rebase.
    const auto* Previous = std::as_const(*Registry).GetSingleton<FWorldOriginState>();
    if (!Previous || *Previous != Tracker.GetState())
    {
        if (!Streaming && !Context.Synchronize<FWorldOriginState>()) { Context.Fail(); return; }
        if (!Registry->SetSingleton(Tracker.GetState())) { Context.Fail(); return; }
    }
    if (Streaming)
    {
        Streaming->UpdateStreaming(Desc.MaxLoadsPerFrame, Desc.MaxActivationsPerFrame, Desc.MaxUnloadsPerFrame);
    }
}

template <ESpaceDimType Dim>
bool TSceneFeature<Dim>::OnAttach(const FGameplayContext& Context)
{
    IECSRegistry* Reg = Context.Registry;
    if (Registry || !Reg || Context.Dimension != Dim || !Context.Services)
    {
        return false;
    }
    if (!Reg->RegisterComponent<FEntityGuidComponent>() || !Reg->RegisterComponent<FHierarchyComponent>()
        || !Reg->RegisterComponent<FLocal>() || !Reg->RegisterComponent<FWorld>()
        || !Reg->RegisterComponent<FSceneBoundsComponent>())
    {
        return false;
    }

    // An external feature can be detached and later reattached. Include sleeping partitions,
    // validate identity and depth before publishing anything, and never rewrite a malformed world.
    decltype(Nodes) Existing;
    decltype(ByGuid) Ids;
    bool Valid = true;
    std::as_const(*Reg).Query().WithInactive().WithAll<FLocal, FWorld>().ForEach(
        [&](FEntity Entity, const FHierarchyComponent& Hierarchy)
        {
            auto& Links = Existing[Entity];
            Links.Parent = Hierarchy.Parent;
            if (const auto* Id = Reg->GetComponentConst<FEntityGuidComponent>(Entity))
            {
                Links.Guid = Id->Guid;
                if (Id->Guid.IsValid() && !Ids.emplace(Id->Guid, Entity).second) { Valid = false; }
            }
        });
    if (!Valid) { return false; }
    // Parenting is authoritative. A partition can disappear during detachment. Re-root its
    // surviving children, then validate the whole topology before committing repaired depths.
    std::vector<FEntity> Order;
    Order.reserve(Existing.size());
    for (auto& [Entity, Links] : Existing)
    {
        const auto It = Existing.find(Links.Parent);
        if (It == Existing.end())
        {
            Links.Parent = KInvalidEntity;
            Order.push_back(Entity);
        }
        else { It->second.Children.push_back(Entity); }
    }
    std::size_t First = 0;
    for (std::uint32_t Depth = 0; First < Order.size(); ++Depth)
    {
        if (Depth > KMaxDepth) { return false; }
        const auto End = Order.size();
        for (; First < End; ++First)
        {
            const auto& Children = Existing.at(Order[First]).Children;
            Order.insert(Order.end(), Children.begin(), Children.end());
        }
    }
    if (Order.size() != Existing.size()) { return false; } // cycle

    try
    {
        if (!OpenBackends(Context)) { CloseBackends(); return false; }
    }
    catch (...)
    {
        CloseBackends();
        return false;
    }
    Registry = Reg;
    Nodes.swap(Existing);
    ByGuid.swap(Ids);
    for (const auto Entity : Order)
    {
        const auto Parent = Nodes.at(Entity).Parent;
        const auto Depth = Parent.IsValid() ? Reg->GetComponentConst<FHierarchyComponent>(Parent)->Depth + 1u : 0u;
        const auto* H = Reg->GetComponentConst<FHierarchyComponent>(Entity);
        if (H->Parent != Parent || H->Depth != Depth)
        {
            *Reg->GetComponent<FHierarchyComponent>(Entity) = {Parent, Depth};
        }
    }
    LifecycleCursor = Reg->GetLifecycleEventSequence();
    if (Index) { Spatial.Bind(*Reg, *Index); }
    return true;
}

template <ESpaceDimType Dim>
void TSceneFeature<Dim>::OnDetach(const FGameplayContext& Context) noexcept
{
    if (!Registry || Context.Registry != Registry) { return; }
    CloseBackends();
    try { (void)Registry->RemoveSingleton<FWorldOriginState>(); }
    catch (...) { ReportError("Scene origin teardown failed"); }
    Registry = nullptr;
    Placements.reset();
    Nodes.clear();
    ByGuid.clear();
    Stats = {};
    LifecycleCursor = 0;
    LastPropagationVersion = 0;
}

template <ESpaceDimType Dim>
bool TSceneFeature<Dim>::IsNode(FEntity Entity) const noexcept
{
    return Registry && Nodes.contains(Entity) && Registry->HasComponent<FHierarchyComponent>(Entity)
        && Registry->HasComponent<FLocal>(Entity) && Registry->HasComponent<FWorld>(Entity);
}

template <ESpaceDimType Dim>
FEntity TSceneFeature<Dim>::FindEntityByGuid(const FEntityGuid& Guid) const noexcept
{
    const auto It = ByGuid.find(Guid);
    return It != ByGuid.end() && IsNode(It->second) ? It->second : KInvalidEntity;
}

template <ESpaceDimType Dim>
bool TSceneFeature<Dim>::TrackExistingEntity(FEntity Entity)
{
    if (!Registry || !Registry->HasComponent<FLocal>(Entity) || !Registry->HasComponent<FWorld>(Entity))
    {
        return false;
    }
    const auto* Link = Registry->GetComponentConst<FHierarchyComponent>(Entity);
    if (!Link || Link->Parent.IsValid() || Link->Depth != 0 || Nodes.contains(Entity)) { return false; }
    const auto* Id = Registry->GetComponentConst<FEntityGuidComponent>(Entity);
    const auto Guid = Id ? Id->Guid : FEntityGuid{};
    if (Guid.IsValid() && FindEntityByGuid(Guid).IsValid()) { return false; }

    const auto It = Nodes.try_emplace(Entity).first;
    It->second.Guid = Guid;
    try
    {
        if (Guid.IsValid()) { ByGuid.insert_or_assign(Guid, Entity); }
    }
    catch (...)
    {
        Nodes.erase(It);
        throw;
    }
    LastPropagationVersion = 0;
    return true;
}

template <ESpaceDimType Dim>
FEntity TSceneFeature<Dim>::SpawnNode(const FEntityGuid& Guid, const typename FSpace::FTransform& Local,
    FExtents HalfExtents, FChunkGroupId Group)
{
    if (!Registry || (Guid.IsValid() && FindEntityByGuid(Guid).IsValid())) { return KInvalidEntity; }
    FSceneBoundsComponent Bounds{};
    if constexpr (Dim == ESpaceDimType::Space2D) { Bounds.LocalHalfExtents = {HalfExtents.X, HalfExtents.Y, 0}; }
    else { Bounds.LocalHalfExtents = HalfExtents; }
    const auto& H = Bounds.LocalHalfExtents;
    if (!std::isfinite(H.X) || !std::isfinite(H.Y) || !std::isfinite(H.Z) || H.X < 0 || H.Y < 0 || H.Z < 0)
    {
        return KInvalidEntity;
    }
    const auto* Origin = std::as_const(*Registry).GetSingleton<FWorldOriginState>();
    FWorld World{};
    SetWorld<Dim>(World, Local, nullptr, Origin ? *Origin : FWorldOriginState{});
    Bounds.RelativeWorldAabb = FSpace::ComputeRelativeWorldAabb(World.Absolute, World.RelativePosition, H);
    if (!Bounds.RelativeWorldAabb.IsValid()) { return KInvalidEntity; }
    const FEntity Entity = Registry->CreateEntityInPartition(Group, FEntityGuidComponent{Guid},
        FHierarchyComponent{}, FLocal{Local}, World, Bounds);
    if (!Entity.IsValid()) { return KInvalidEntity; }
    try
    {
        if (TrackExistingEntity(Entity)) { return Entity; }
    }
    catch (...)
    {
        (void)Registry->DestroyEntity(Entity);
        throw;
    }
    (void)Registry->DestroyEntity(Entity);
    return KInvalidEntity;
}

template <ESpaceDimType Dim>
void TSceneFeature<Dim>::UpdateDepth(FEntity Root, std::uint32_t Depth)
{
    auto* H = Registry->GetComponent<FHierarchyComponent>(Root);
    if (!H) { return; }
    const auto& Links = Nodes.at(Root);
    H->Parent = Links.Parent;
    H->Depth = Depth;
    for (const FEntity Child : Links.Children) { UpdateDepth(Child, Depth + 1); }
}

template <ESpaceDimType Dim>
std::uint32_t TSceneFeature<Dim>::Height(FEntity Root) const
{
    std::uint32_t Max = 0;
    for (const FEntity Child : Nodes.at(Root).Children) { Max = std::max(Max, 1u + Height(Child)); }
    return Max;
}

template <ESpaceDimType Dim>
bool TSceneFeature<Dim>::SetParent(FEntity Child, FEntity Parent)
{
    ReconcileDeletedEntities();
    if (!IsNode(Child) || (Parent.IsValid() && !IsNode(Parent))) { return false; }
    auto& Links = Nodes.at(Child);
    if (Parent == Links.Parent) { return true; }

    // Count ancestors from the maintained links. Validate the entire subtree before detaching it.
    std::uint32_t Depth = 0;
    for (auto Cursor = Parent; Cursor.IsValid(); Cursor = Nodes.at(Cursor).Parent)
    {
        if (Cursor == Child || ++Depth > KMaxDepth) { return false; }
    }
    if (Depth + Height(Child) > KMaxDepth) { return false; }
    if (Parent.IsValid()) { Nodes.at(Parent).Children.push_back(Child); }
    Unlink(Child, Links.Parent);
    Links.Parent = Parent;
    UpdateDepth(Child, Depth);
    return true;
}

template <ESpaceDimType Dim>
FEntity TSceneFeature<Dim>::GetParent(FEntity Entity) const noexcept
{
    const auto It = Nodes.find(Entity);
    if (It == Nodes.end() || !IsNode(Entity) || !IsNode(It->second.Parent)) { return KInvalidEntity; }
    return It->second.Parent;
}

template <ESpaceDimType Dim>
void TSceneFeature<Dim>::GetChildren(FEntity Parent, std::vector<FEntity>& OutChildren) const
{
    OutChildren.clear();
    if (!IsNode(Parent)) { return; }
    const auto& Children = Nodes.at(Parent).Children;
    OutChildren.reserve(Children.size());
    for (const auto Child : Children)
    {
        if (IsNode(Child)) { OutChildren.push_back(Child); }
    }
}

template <ESpaceDimType Dim>
void TSceneFeature<Dim>::Unlink(FEntity Child, FEntity Parent)
{
    if (!Parent.IsValid()) { return; }
    auto& Siblings = Nodes.at(Parent).Children;
    if (!Siblings.empty() && Siblings.back() == Child) { Siblings.pop_back(); }
    else { std::erase(Siblings, Child); }
}

template <ESpaceDimType Dim>
void TSceneFeature<Dim>::Prune(FEntity Entity)
{
    const auto It = Nodes.find(Entity);
    if (It == Nodes.end()) { return; }
    const auto& Links = It->second;
    // A streamed replacement may already own the same persistent identity.
    const auto Id = ByGuid.find(Links.Guid);
    if (Id != ByGuid.end() && Id->second == Entity) { ByGuid.erase(Id); }
    Unlink(Entity, Links.Parent);
    for (const auto Child : Links.Children)
    {
        Nodes.at(Child).Parent = KInvalidEntity;
        UpdateDepth(Child, 0);
    }
    Nodes.erase(It);
}

template <ESpaceDimType Dim>
std::size_t TSceneFeature<Dim>::ReconcileDeletedEntities()
{
    if (!Registry || LifecycleCursor == Registry->GetLifecycleEventSequence()) { return 0; }
    const auto Before = Nodes.size();
    std::vector<FEcsLifecycleEvent> Events;
    bool Overflow = false;
    (void)Registry->ReadLifecycleEvents(LifecycleCursor, Events, nullptr, &Overflow);
    if (Overflow)
    {
        for (auto It = Nodes.begin(); It != Nodes.end(); )
        {
            const FEntity E = (It++)->first;
            if (!IsNode(E)) { Prune(E); }
        }
    }
    else
    {
        for (const auto& Event : Events)
        {
            if (!IsNode(Event.Entity)) { Prune(Event.Entity); }
        }
    }
    return Before - Nodes.size();
}

template <ESpaceDimType Dim>
bool TSceneFeature<Dim>::DestroyNode(FEntity Entity)
{
    ReconcileDeletedEntities();
    if (!IsNode(Entity)) { return false; }
    if (Desc.ParentDestroyPolicy == EParentDestroyPolicy::DestroySubtree)
    {
        // Parents outlive descendants. Removing the last sibling avoids shifting the remaining ones.
        const auto& Children = Nodes.at(Entity).Children;
        while (!Children.empty())
        {
            if (!DestroyNode(Children.back())) { return false; }
        }
    }
    if (!Registry->DestroyEntity(Entity)) { return false; }
    Prune(Entity);
    LifecycleCursor = Registry->GetLifecycleEventSequence();
    return true;
}

template <ESpaceDimType Dim>
void TSceneFeature<Dim>::Propagate(const FWorldOriginState& Origin, FTaskSystem* Tasks, bool Full)
{
    // A local edit invalidates its changed chunks and their descendants. Rebuild the active
    // layers on rebase, topology/visibility changes or dense edits. Collect the dirty set
    // before taking any writable world or bounds columns.
    std::vector<FEntityChunkView> Dirty;
    if (!Full)
    {
        std::as_const(*Registry).Query().WithInactive().template WithChangedSinceVersion<FLocal>(
            LastPropagationVersion).CollectChunks(Dirty);
        if (Dirty.empty()) { LastPropagationVersion = Registry->GetComponentWriteVersion(); return; }
        std::size_t Count = 0;
        for (const auto& Chunk : Dirty)
        {
            Count += Chunk.Count();
            if (!Chunk.bActive || Count >= Nodes.size() / 2) { Full = true; break; }
        }
    }
    // Gather once on the driver. Workers never obtain mutable ECS access, update write versions
    // or change archetypes. No component pointers survive the depth's join or escape OnTick.
    struct FRow
    {
        const FLocal* Local;
        const FWorld* Parent;
        FWorld* World;
        FSceneBoundsComponent* Bounds;
    };
    std::array<std::vector<FRow>, KMaxDepth + 1> Layers;
    if (Full) { Stats.MaxHierarchyDepth = 0; }
    std::unordered_set<FEntity, FEntityHasher> RequiredAncestors;
    const auto Gather = [&](FEntity E, const FHierarchyComponent& H, const FLocal& Local, FWorld& World)
    {
        const auto It = Nodes.find(E);
        if (It == Nodes.end()) { return; }
        // A parent must be read from a completed layer, even if a client edited topology directly.
        const auto* ParentLink = Registry->GetComponentConst<FHierarchyComponent>(H.Parent);
        if (H.Depth > KMaxDepth || H.Parent != It->second.Parent
            || (H.Parent.IsValid() ? (!ParentLink || !H.Depth || ParentLink->Depth != H.Depth - 1) : H.Depth != 0))
        {
            throw std::logic_error("Scene topology must be changed through SetParent");
        }
        const auto* Parent = H.Parent.IsValid() ? Registry->GetComponentConst<FWorld>(H.Parent) : nullptr;
        Layers[H.Depth].push_back({&Local, Parent, &World, Registry->GetComponent<FSceneBoundsComponent>(E)});
        Stats.MaxHierarchyDepth = std::max(Stats.MaxHierarchyDepth, H.Depth);
    };

    const auto GatherActive = [&](FEntity E, const FHierarchyComponent& H, const FLocal& Local, FWorld& World)
    {
        Gather(E, H, Local, World);
        // A live child may refer across a streaming boundary. Include just its sleeping
        // ancestors for transform propagation. They remain absent from queries and the index.
        if (!H.Parent.IsValid() || !Nodes.contains(E)) { return; }
        auto Cursor = H.Parent;
        while (Cursor.IsValid() && !Registry->IsPartitionGroupActive(Registry->GetEntityPartitionGroup(Cursor)))
        {
            if (!RequiredAncestors.insert(Cursor).second) { break; }
            const auto* Link = Registry->GetComponentConst<FHierarchyComponent>(Cursor);
            const auto* Pose = Registry->GetComponentConst<FLocal>(Cursor);
            auto* Absolute = Registry->GetComponent<FWorld>(Cursor);
            if (!Link || !Pose || !Absolute) { throw std::logic_error("Incomplete scene ancestor"); }
            Gather(Cursor, *Link, *Pose, *Absolute);
            Cursor = Link->Parent;
        }
    };

    if (Full)
    {
        Registry->Query().ForEach(GatherActive);
    }
    else
    {
        std::vector<FEntity> Pending;
        const auto Pass = Stats.PropagationCount + 1;
        const auto Enqueue = [&](FEntity E)
        {
            const auto It = Nodes.find(E);
            if (It == Nodes.end() || It->second.QueuedPass == Pass) { return; }
            It->second.QueuedPass = Pass;
            Pending.push_back(E);
        };
        for (const auto& Chunk : Dirty)
        {
            for (const auto E : Chunk.GetEntities()) { Enqueue(E); }
        }
        for (std::size_t I = 0; I < Pending.size(); ++I)
        {
            const FEntity E = Pending[I];
            for (const auto Child : Nodes.at(E).Children) { Enqueue(Child); }
            if (!Registry->IsPartitionGroupActive(Registry->GetEntityPartitionGroup(E))) { continue; }
            const auto* Link = Registry->GetComponentConst<FHierarchyComponent>(E);
            const auto* Pose = Registry->GetComponentConst<FLocal>(E);
            auto* Absolute = Registry->GetComponent<FWorld>(E);
            if (!Link || !Pose || !Absolute) { throw std::logic_error("Incomplete scene node"); }
            GatherActive(E, *Link, *Pose, *Absolute);
        }
        if (Pending.empty()) { LastPropagationVersion = Registry->GetComponentWriteVersion(); return; }
    }

    for (std::uint32_t Depth = 0; Depth <= Stats.MaxHierarchyDepth; ++Depth)
    {
        const auto& Layer = Layers[Depth];
        if (Layer.empty()) { continue; }
        const auto Run = [&Layer, &Origin](std::size_t First, std::size_t End)
        {
            for (auto I = First; I < End; ++I)
            {
                const auto& Row = Layer[I];
                SetWorld<Dim>(*Row.World, Row.Local->Value, Row.Parent, Origin);
                if (Row.Bounds)
                {
                    Row.Bounds->RelativeWorldAabb = FSpace::ComputeRelativeWorldAabb(
                        Row.World->Absolute, Row.World->RelativePosition, Row.Bounds->LocalHalfExtents);
                }
            }
        };
        constexpr std::size_t Grain = 256;
        if (Tasks && Layer.size() > Grain)
        {
            const auto Handle = Tasks->ParallelFor("Scene.Transforms", Layer.size(), Grain,
                [Run](FTaskBuilder&) { return Run; });
            if (!Handle.IsValid()) { throw std::logic_error("Scene propagation requires an open task frame"); }
            Tasks->Wait(Handle);
        }
        else { Run(0, Layer.size()); }
        Stats.LastUpdatedNodeCount += Layer.size();
    }
    ++Stats.PropagationCount;
    LastPropagationVersion = Registry->GetComponentWriteVersion();
}

template <ESpaceDimType Dim>
void TSceneFeature<Dim>::OnTick(const FGameplayTickContext& Context)
{
    if (!Registry || Context.Registry != Registry) { return; }
    FTaskSystem* Tasks = Context.Tasks;
    if (!Context.Synchronize<FLocal, FWorld, FHierarchyComponent, FSceneBoundsComponent>())
    {
        Context.Fail();
        return;
    }
    ReconcileDeletedEntities();
    Stats.LastUpdatedNodeCount = 0;
    // Clock and origin writes do not invalidate component-derived transforms.
    if (Context.bOriginRebased || LastPropagationVersion != Registry->GetComponentWriteVersion())
    {
        const bool Full = !LastPropagationVersion || Context.bOriginRebased
            || Changed<FHierarchyComponent>(*Registry, LastPropagationVersion)
            || Changed<FSceneBoundsComponent>(*Registry, LastPropagationVersion);
        Propagate(Tracker.GetState(), Tasks, Full);
    }
    // OnOriginShift already shifted the shared index, even when the origin ring wrapped.
    if (Index && !Spatial.SyncFromRegistry([this](FEntity E, const FSceneBoundsComponent& B)
    {
        return Nodes.contains(E) ? B.RelativeWorldAabb : FAabb3::Empty();
    })) { Context.Fail(); }
}

template <ESpaceDimType Dim>
FSceneSnapshotItem TSceneFeature<Dim>::Snapshot(FEntity Entity, const FWorld& World,
    const FSceneBoundsComponent& Bounds) const
{
    FSceneSnapshotItem Item{};
    Item.Entity = Entity;
    Item.Guid = Nodes.at(Entity).Guid;
    Item.RelativeWorldAabb = Bounds.RelativeWorldAabb;
    if constexpr (Dim == ESpaceDimType::Space2D)
    {
        Item.RelativePosition = {World.RelativePosition.X, World.RelativePosition.Y, 0};
        Item.Rotation = FQuat::FromAxisAngle({0, 0, 1}, World.Absolute.RotationRad);
        Item.Scale = {World.Absolute.Scale.X, World.Absolute.Scale.Y, 1};
    }
    else if constexpr (Dim == ESpaceDimType::Space2_5D)
    {
        Item.RelativePosition = World.RelativePosition;
        Item.Rotation = FQuat::FromAxisAngle({0, 0, 1}, World.Absolute.YawRad);
        Item.Scale = World.Absolute.Scale;
        Item.FloorLayer = World.Absolute.FloorLayer;
    }
    else
    {
        Item.RelativePosition = World.RelativePosition;
        Item.Rotation = World.Absolute.Rotation;
        Item.Scale = World.Absolute.Scale;
    }
    return Item;
}

template <ESpaceDimType Dim>
void TSceneFeature<Dim>::ExtractSnapshotInBox(const FAabb3& Box, std::vector<FSceneSnapshotItem>& Out) const
{
    Out.clear();
    if (!Registry || !Box.IsValid()) { return; }
    std::as_const(*Registry).Query().WithAll<FLocal, FHierarchyComponent>().ForEach(
        [&](FEntity E, const FWorld& World, const FSceneBoundsComponent& Bounds)
        {
            const auto& B = Bounds.RelativeWorldAabb;
            if (!B.IsValid() || !Nodes.contains(E)) { return; }
            if constexpr (Dim == ESpaceDimType::Space2D)
            {
                if (!FAabb2{Box.Min.XY(), Box.Max.XY()}.Intersects({B.Min.XY(), B.Max.XY()})) { return; }
            }
            else if (!Box.Intersects(B)) { return; }
            Out.push_back(Snapshot(E, World, Bounds));
        });
    SortSnapshot(Out);
}

template <ESpaceDimType Dim>
void TSceneFeature<Dim>::ExtractSnapshotForEntities(std::span<const FEntity> Candidates,
    std::vector<FSceneSnapshotItem>& Out) const
{
    Out.clear();
    if (!Registry) { return; }
    Out.reserve(Candidates.size());
    for (const auto Entity : Candidates)
    {
        if (!IsNode(Entity) || !Registry->IsPartitionGroupActive(Registry->GetEntityPartitionGroup(Entity))) { continue; }
        const auto* Bounds = Registry->GetComponentConst<FSceneBoundsComponent>(Entity);
        if (Bounds && Bounds->RelativeWorldAabb.IsValid())
        {
            Out.push_back(Snapshot(Entity, *Registry->GetComponentConst<FWorld>(Entity), *Bounds));
        }
    }
    SortSnapshot(Out);
}

template <ESpaceDimType Dim>
FSceneGraphStats TSceneFeature<Dim>::GetStats() const noexcept
{
    auto Result = Stats;
    Result.TrackedNodeCount = Nodes.size();
    Result.TrackedGuidCount = ByGuid.size();
    return Result;
}

template class TSceneFeature<ESpaceDimType::Space2D>;
template class TSceneFeature<ESpaceDimType::Space2_5D>;
template class TSceneFeature<ESpaceDimType::Space3D>;

} // namespace Maho
