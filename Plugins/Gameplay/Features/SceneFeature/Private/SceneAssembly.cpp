// Copyright (c) 2026 Maho Engine contributors.
#include <SceneFeature/SceneAssembly.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Maho
{
namespace
{
template<ESpaceDimType D>
bool DecodeTransform(const FScenePose& Pose, TLocalTransformComponent<D>& Local)
{
    const auto& P = Pose.Position;
    const auto& Q = Pose.Rotation;
    const auto& S = Pose.Scale;
    auto& T = Local.Value;
    if constexpr (D == ESpaceDimType::Space3D)
    {
        if (Pose.Floor) { return false; }
        T = {{P[0], P[1], P[2]}, {Q[0], Q[1], Q[2], Q[3]}, {S[0], S[1], S[2]}};
    }
    else
    {
        if (Q[0] != 0 || Q[1] != 0) { return false; }
        const float Yaw = 2.f * std::atan2(Q[2], Q[3]);
        if constexpr (D == ESpaceDimType::Space2D)
        {
            if (Pose.Floor || P[2] != 0 || S[2] != 1) { return false; }
            T = {{P[0], P[1]}, Yaw, {S[0], S[1]}};
        }
        else { T = {{P[0], P[1]}, P[2], Yaw, {S[0], S[1], S[2]}, Pose.Floor}; }
    }
    return true;
}

template<ESpaceDimType D>
bool ComputeWorld(const TWorldTransformComponent<D>* Parent, const TLocalTransformComponent<D>& Local,
    const FWorldOriginState& Origin, TWorldTransformComponent<D>& World, FSceneBoundsComponent& Bounds)
{
    using S = TSpaceTraits<D>;
    if constexpr (D == ESpaceDimType::Space2_5D)
    {
        const auto Floor = std::int64_t(Local.Value.FloorLayer) + (Parent ? Parent->Absolute.FloorLayer : 0);
        if (Floor > INT32_MAX || Floor < INT32_MIN) { return false; }
    }
    World.Absolute = Parent ? S::ComposeTransform(Parent->Absolute, Local.Value) : Local.Value;
    if constexpr (D == ESpaceDimType::Space2D)
        World.RelativePosition = Origin.ToRelativeFloat2D(World.Absolute.Position);
    else
        World.RelativePosition = Origin.ToRelativeFloat(S::GetAbsolutePosition3d(World.Absolute));
    Bounds.RelativeWorldAabb = S::ComputeRelativeWorldAabb(World.Absolute, World.RelativePosition, Bounds.LocalHalfExtents);
    return Bounds.RelativeWorldAabb.IsValid();
}

// Parent handle fixups touch only the staged ECS copy. The live scene indexes
// are published using the committed handles, never the tentative ones.
bool ResolveParent(void* Data, std::span<const FEntity> Handles, std::span<std::byte> Bytes) noexcept
{
    const auto Index = *static_cast<const std::size_t*>(Data);
    if (Index >= Handles.size() || !Handles[Index].IsValid() || Bytes.size() != sizeof(FHierarchyComponent))
        return false;
    std::memcpy(Bytes.data() + offsetof(FHierarchyComponent, Parent), &Handles[Index], sizeof(FEntity));
    return true;
}

template<class T>
FEcsComponentWrite MakeSceneWrite(const T& Value)
{
    return {MakeComponentDesc<T>(), std::as_bytes(std::span(&Value, 1))};
}

bool Reserved(const void* Id)
{
    return Id == TypeToken<FEntityGuidComponent>() || Id == TypeToken<FHierarchyComponent>()
        || Id == TypeToken<FSceneBoundsComponent>() || Id == TypeToken<FLocalTransform2DComponent>()
        || Id == TypeToken<FLocalTransform2_5DComponent>() || Id == TypeToken<FLocalTransform3DComponent>()
        || Id == TypeToken<FWorldTransform2DComponent>() || Id == TypeToken<FWorldTransform2_5DComponent>()
        || Id == TypeToken<FWorldTransform3DComponent>();
}
} // namespace

template<ESpaceDimType D>
bool TSceneAssembly<D>::Apply(TSceneFeature<D>& Scene, const FScenePlan& Plan, const FSceneBinder& Bind,
    std::string& Error, FChunkGroupId Group, std::uint64_t PolicyVersion)
{
    return Commit(Scene, &Plan, Bind, Error, Group, PolicyVersion);
}

template<ESpaceDimType D>
bool TSceneAssembly<D>::Unload(TSceneFeature<D>& Scene, std::string& Error)
{
    return Commit(Scene, nullptr, {}, Error, Partition, 0);
}

template<ESpaceDimType D>
bool TSceneAssembly<D>::Commit(TSceneFeature<D>& Scene, const FScenePlan* Plan, const FSceneBinder& Bind,
    std::string& Error, FChunkGroupId Group, std::uint64_t PolicyVersion)
{
    using FLocal = TLocalTransformComponent<D>;
    using FWorld = TWorldTransformComponent<D>;
    using FLinks = typename TSceneFeature<D>::FLinks;
    Error.clear();
    if (Applying || Scene.Assembling || !Scene.Registry) { Error = "Scene is detached or busy"; return false; }
    const auto Instance = Previous.Instance();
    if (Plan && (!Plan->Instance().IsValid() || !PolicyVersion ||
        (Instance.IsValid() && (Plan->Instance() != Instance || Group != Partition))))
    {
        Error = "Invalid scene placement, partition or policy version";
        return false;
    }
    if (World && World != Scene.Placements) { Error = "Placement belongs to another world"; return false; }
    Applying = Scene.Assembling = true;
    struct FScope
    {
        bool& Applying;
        TSceneFeature<D>& Scene;
        FEntityGuid ReservedRoot{};
        ~FScope()
        {
            if (ReservedRoot.IsValid()) { Scene.Placements->erase(ReservedRoot); }
            Applying = Scene.Assembling = false;
        }
    } Scope{Applying, Scene};
    try
    {
        auto& Registry = *Scene.Registry;
        // Never reconcile unrelated external deletions inside this transaction.
        // The owner handles those at its normal scene synchronization point.
        const FScenePlan Next = Plan ? *Plan : FScenePlan{};
        if (Plan && !World)
        {
            if (!Scene.Placements) { Scene.Placements = std::make_shared<typename TSceneFeature<D>::FPlacements>(); }
            if (!Scene.Placements->insert(Next.Instance()).second)
            {
                Error = "Duplicate scene placement " + Next.Instance().ToString();
                return false;
            }
            Scope.ReservedRoot = Next.Instance();
        }
        const auto Nodes = Next.Nodes();
        const auto Prior = Previous.Nodes();
        const auto Reject = [&](const char* Why, FEntityGuid Id)
        {
            Error = std::string(Why) + " [" + Id.ToString() + "]";
            return false;
        };
        FSceneAssemblyStats Stats{};
        const auto Finish = [&]() noexcept
        {
            if (!Plan && World) { World->erase(Instance); }
            Scope.ReservedRoot = {};
            Previous = Next;
            World = Plan ? Scene.Placements : nullptr;
            CheckedVersion = Registry.GetComponentWriteVersion();
            CheckedLifecycle = Registry.GetLifecycleEventSequence();
            Partition = Group;
            Policy = PolicyVersion;
            Last = Stats;
        };
        // Removals/destruction advance the lifecycle sequence. A group move
        // stamps every column of its destination, including inactive chunks.
        // A gameplay write to an unrelated column cannot change ownership.
        const auto Touched = [&]<class T>()
        {
            return std::as_const(Registry).Query().WithInactive().template WithAll<T>()
                .template WithChangedSinceVersion<T>(CheckedVersion).ChunkCount() != 0;
        };
        if (!Live.empty() && (CheckedLifecycle != Registry.GetLifecycleEventSequence()
            || (CheckedVersion != Registry.GetComponentWriteVersion()
                && (Touched.template operator()<FEntityGuidComponent>()
                    || Touched.template operator()<FHierarchyComponent>()))))
        {
            for (std::size_t I = 0; I < Live.size(); ++I)
            {
                const auto& Record = Live[I];
                const auto Key = Prior[I].Guid;
                const auto E = Record.Entity;
                const auto* H = Registry.template GetComponentConst<FHierarchyComponent>(E);
                const auto* Id = Registry.template GetComponentConst<FEntityGuidComponent>(E);
                if (!H || !Id || Id->Guid != Key || Scene.FindEntityByGuid(Key) != E ||
                    Registry.GetEntityPartitionGroup(E) != Group || H->Depth != Record.Depth ||
                    H->Parent != Record.Parent || Scene.Nodes.at(E).Parent != H->Parent ||
                    !Registry.template HasComponent<FSceneBoundsComponent>(E))
                    return Reject("Placement ownership changed", Key);
                for (const auto& Col : Record.Columns)
                    if (!Registry.HasComponentRaw(E, Col.Id)) { return Reject("Managed component lost", Key); }
            }
        }

        bool Topology = Nodes.size() != Prior.size();
        const auto Extents = [](const auto& H) -> decltype(FSceneBoundsComponent::LocalHalfExtents)
        {
            return {H[0], H[1], D == ESpaceDimType::Space2D ? 0.f : H[2]};
        };
        bool Spatial = false;
        std::vector<std::size_t> Changed;
        std::vector<std::size_t> Removed;
        if (Nodes.data() != Prior.data() || Policy != PolicyVersion)
        {
            for (std::size_t I = 0; I < Nodes.size(); ++I)
            {
                const auto& Node = Nodes[I];
                const bool Aligned = I < Prior.size() && Prior[I].Guid == Node.Guid;
                const auto* Before = Aligned ? &Prior[I] : Previous.Find(Node.Guid);
                if (!Before)
                {
                    if (Scene.ByGuid.contains(Node.Guid)) { return Reject("Duplicate live node", Node.Guid); }
                    ++Stats.Created;
                    Topology = true;
                }
                else
                {
                    Topology |= !Aligned || Before->Parent != Node.Parent;
                    if (Policy == PolicyVersion && *Before == Node) { continue; }
                    ++Stats.Updated;
                    Spatial |= Before->Local != Node.Local || Extents(Before->HalfExtents) != Extents(Node.HalfExtents);
                }
                Changed.push_back(I);
            }
        }
        Stats.Unchanged = Nodes.size() - Changed.size();
        if (Topology)
        {
            for (std::size_t I = 0; I < Live.size(); ++I)
            {
                if (!Next.Find(Prior[I].Guid)) { Removed.push_back(I); }
                for (const auto Child : Scene.Nodes.at(Live[I].Entity).Children)
                    if (!Previous.Find(Scene.Nodes.at(Child).Guid))
                        return Reject("External child attached", Prior[I].Guid);
            }
            Stats.Removed = Removed.size();
        }
        if (!Topology && Changed.empty()) { Finish(); return true; }

        struct FResolved
        {
            FWorld World{};
            bool Moved{};
        };
        struct FPatch
        {
            FEntityGuidComponent Id;
            FHierarchyComponent Hierarchy;
            FLocal Local;
            FSceneBoundsComponent Bounds;
            std::size_t ParentEdit{};
            std::vector<FSceneRow::FEntry> Values;
            std::vector<FEcsComponentWrite> Writes;
            std::vector<const void*> Remove;
            std::vector<FColumn> Columns;
            std::size_t Index{};
            bool Rebound{};
        };
        const bool Walk = Topology || Spatial;
        std::vector<FResolved> Resolved(Walk ? Nodes.size() : 0);
        std::vector<FRecord> Staged(Topology ? Nodes.size() : 0);
        std::deque<FPatch> Patches;
        std::vector<FEcsEntityEdit> Edits;
        decltype(Scene.Nodes) Links;
        decltype(Scene.ByGuid) NewIds;
        Edits.reserve(Changed.size() + Stats.Removed);
        if (Topology) { Links.reserve(Nodes.size()); NewIds.reserve(Stats.Created); }
        const auto* OriginPtr = std::as_const(Registry).template GetSingleton<FWorldOriginState>();
        const auto Origin = OriginPtr ? *OriginPtr : FWorldOriginState{};

        // A definition-only edit never decodes transforms or builds hierarchy tables.
        // The ordered delta list also avoids a second deep equality pass.
        std::size_t Cursor = 0;
        for (std::size_t Step = 0; Step < (Walk ? Nodes.size() : Changed.size()); ++Step)
        {
            const auto I = Walk ? Step : Changed[Step];
            const auto& Node = Nodes[I];
            const bool Rebind = Cursor < Changed.size() && I == Changed[Cursor];
            if (Rebind) { ++Cursor; }
            const auto* Before = Topology ? Previous.Find(Node.Guid) : &Prior[I];
            const auto* Record = Before ? &Live[static_cast<std::size_t>(Before - Prior.data())] : nullptr;
            const auto E = Record ? Record->Entity : KInvalidEntity;
            const auto* Parent = Walk && Node.Parent.IsValid() ? Next.Find(Node.Parent) : nullptr;
            const auto ParentIndex = Parent ? static_cast<std::size_t>(Parent - Nodes.data()) : 0;
            bool Reparent = false;
            if (Topology)
            {
                auto& Row = Staged[I];
                // A generation of zero is reserved for local placeholders only.
                Row.Entity = Record ? E : FEntity{static_cast<std::uint32_t>(Edits.size()), 0};
                Row.Parent = Parent ? Staged[ParentIndex].Entity : KInvalidEntity;
                Row.Depth = Parent ? Staged[ParentIndex].Depth + 1 : 0;
                if (!Rebind) { Row.Columns = Record->Columns; }
                Reparent = !Record || Row.Parent != Record->Parent || Row.Depth != Record->Depth;
                auto& Link = Links[Row.Entity];
                Link.Guid = Node.Guid;
                if (Parent)
                {
                    Link.Parent = Row.Parent;
                    Links.at(Link.Parent).Children.push_back(Row.Entity);
                }
                if (!Record) { NewIds.emplace(Node.Guid, Row.Entity); }
            }

            const bool PoseChanged = !Before || Node.Local != Before->Local;
            const bool BoundsChanged = !Before || Extents(Node.HalfExtents) != Extents(Before->HalfExtents);
            const bool Moved = PoseChanged || Reparent || (Parent && Resolved[ParentIndex].Moved);
            FLocal Local{};
            FSceneBoundsComponent Bounds{};
            if (Walk)
            {
                auto& Slot = Resolved[I];
                Slot.Moved = Moved;
                if (!DecodeTransform<D>(Node.Local, Local)) { return Reject("Pose incompatible with dimension", Node.Guid); }
                Bounds.LocalHalfExtents = Extents(Node.HalfExtents);
                if (Before)
                {
                    const auto& Actual = *Registry.template GetComponentConst<FLocal>(E);
                    if (PoseChanged)
                    {
                        FLocal Default;
                        if (!DecodeTransform<D>(Before->Local, Default) ||
                            (Actual.Value != Default.Value && Actual.Value != Local.Value))
                            return Reject("Authored pose conflicts with runtime", Node.Guid);
                    }
                    else { Local = Actual; }
                    const auto Current = Registry.template GetComponentConst<FSceneBoundsComponent>(E)->LocalHalfExtents;
                    if (!BoundsChanged) { Bounds.LocalHalfExtents = Current; }
                    else if (Current != Extents(Before->HalfExtents) && Current != Bounds.LocalHalfExtents)
                        return Reject("Authored bounds conflict with runtime", Node.Guid);
                }
                if (!ComputeWorld<D>(Parent ? &Resolved[ParentIndex].World : nullptr, Local, Origin, Slot.World, Bounds))
                    return Reject("Invalid world pose or bounds", Node.Guid);
            }
            if (!Rebind && !Moved) { continue; }
            auto& Patch = Patches.emplace_back();
            auto& Writes = Patch.Writes;
            Patch.Index = I;
            Patch.Rebound = Rebind;
            if (!Before) { Patch.Id.Guid = Node.Guid; Writes.push_back(MakeSceneWrite(Patch.Id)); }
            if (Reparent)
            {
                Patch.Hierarchy = {Staged[I].Parent, Staged[I].Depth};
                auto HierarchyWrite = MakeSceneWrite(Patch.Hierarchy);
                if (Parent && !Staged[I].Parent.IsValid())
                {
                    Patch.ParentEdit = Staged[I].Parent.Index;
                    HierarchyWrite.Resolve = ResolveParent;
                    HierarchyWrite.Context = &Patch.ParentEdit;
                }
                Writes.push_back(HierarchyWrite);
            }
            if (PoseChanged) { Patch.Local = Local; Writes.push_back(MakeSceneWrite(Patch.Local)); }
            if (Moved) { Writes.push_back(MakeSceneWrite(Resolved[I].World)); }
            if (BoundsChanged || Moved) { Patch.Bounds = Bounds; Writes.push_back(MakeSceneWrite(Patch.Bounds)); }

            if (Rebind)
            {
                FSceneRow Row;
                if ((!Bind && (!Node.Components.empty() || !Node.Bindings.empty())) ||
                    (Bind && !Bind(Node, Row)) || !Row.Valid)
                    return Reject("Project rejected scene node", Node.Guid);
                Patch.Values = std::move(Row.Entries);
                auto& Columns = Topology ? Staged[I].Columns : Patch.Columns;
                for (const auto& Value : Patch.Values)
                {
                    const auto Id = Value.Desc.TypeId;
                    if (Reserved(Id)) { return Reject("Reserved scene component", Node.Guid); }
                    const FColumn* Managed = nullptr;
                    if (Record)
                    {
                        const auto It = std::ranges::find(Record->Columns, Id, &FColumn::Id);
                        if (It != Record->Columns.end()) { Managed = &*It; }
                    }
                    const bool Exists = Record && Registry.HasComponentRaw(E, Id);
                    if (Exists != (Managed != nullptr) || (Managed && Value.StateVersion != Managed->StateVersion))
                        return Reject("Component ownership or state schema conflict", Node.Guid);
                    Columns.push_back({Id, Value.StateVersion});
                    if (!Value.StateVersion || !Exists) { Writes.push_back({Value.Desc, Value.Bytes}); }
                }
                if (Record)
                {
                    for (const auto& Was : Record->Columns)
                    {
                        if (std::ranges::find(Columns, Was.Id, &FColumn::Id) != Columns.end()) { continue; }
                        if (Was.StateVersion) { return Reject("State removal requires migration", Node.Guid); }
                        Patch.Remove.push_back(Was.Id);
                    }
                }
            }
            if (!Writes.empty() || !Patch.Remove.empty())
                Edits.push_back({E, Writes, Patch.Remove, false, Before ? KGlobalChunkGroup : Group});
        }

        for (const auto I : Removed) { Edits.push_back({Live[I].Entity, {}, {}, true}); }
        Stats.Edits = Edits.size();
        std::vector<FEntity> Handles(Edits.size());
        if (Stats.Created)
        {
            Scene.Nodes.reserve(Scene.Nodes.size() + Stats.Created);
            Scene.ByGuid.reserve(Scene.ByGuid.size() + Stats.Created);
        }
        if (!Edits.empty() && !Registry.ApplyBatchRaw(Edits, Handles))
        {
            Error = "Scene component batch rejected";
            return false;
        }

        // Index nodes, buckets, child lists and column lists are already staged.
        // Only transfer handles and swap values. No callbacks or registry writes.
        const auto Publish = [&]() noexcept
        {
            if (!Topology)
            {
                for (auto& Patch : Patches)
                {
                    if (Patch.Rebound) { Live[Patch.Index].Columns.swap(Patch.Columns); }
                }
                Finish();
                return;
            }
            const auto Actual = [&](FEntity Id) { return Id.IsValid() ? Id : Handles[Id.Index]; };
            for (const auto I : Removed)
            {
                Scene.Nodes.erase(Live[I].Entity);
                Scene.ByGuid.erase(Prior[I].Guid);
            }
            for (auto& Row : Staged)
            {
                Row.Entity = Actual(Row.Entity);
                if (Row.Depth) { Row.Parent = Actual(Row.Parent); }
            }
            while (!Links.empty())
            {
                auto Item = Links.extract(Links.begin());
                auto& Link = Item.mapped();
                if (Next.Find(Link.Guid)->Parent.IsValid()) { Link.Parent = Actual(Link.Parent); }
                for (auto& Child : Link.Children) { Child = Actual(Child); }
                if (Item.key().IsValid()) { Scene.Nodes.at(Item.key()) = std::move(Link); }
                else
                {
                    Item.key() = Actual(Item.key());
                    Scene.Nodes.insert(std::move(Item));
                }
            }
            while (!NewIds.empty())
            {
                auto Item = NewIds.extract(NewIds.begin());
                Item.mapped() = Actual(Item.mapped());
                Scene.ByGuid.insert(std::move(Item));
            }
            Live.swap(Staged);
            Scene.LastPropagationVersion = 0;
            Finish();
        };
        Publish();
        return true;
    }
    catch (const std::exception& Exception) { Error = Exception.what(); }
    catch (...) { Error = "Scene preparation failed"; }
    return false;
}

template class TSceneAssembly<ESpaceDimType::Space2D>;
template class TSceneAssembly<ESpaceDimType::Space2_5D>;
template class TSceneAssembly<ESpaceDimType::Space3D>;
} // namespace Maho
