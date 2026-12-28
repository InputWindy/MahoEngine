// Copyright (c) 2026 Maho Engine contributors.
#include "MeshMaterialBindings.h"
#include <RenderScene/IRenderScene.h>
#include <SceneComponent/SceneComponents.h>

#include <array>
#include <bitset>
#include <cmath>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace Maho::Gameplay
{
namespace
{
template <ESpaceDimType Dim>
bool SetTransform(FRenderProxy& Proxy, const TWorldTransformComponent<Dim>& World) noexcept
{
    // FromAxisAngle maps non-finite angles to identity. Reject them before conversion.
    if constexpr (Dim == ESpaceDimType::Space2D)
    {
        if (!std::isfinite(World.Absolute.RotationRad)) { return false; }
        Proxy.RelativePosition = {World.RelativePosition.X, World.RelativePosition.Y, 0};
        if (World.Absolute.RotationRad != 0)
        {
            Proxy.Rotation = FQuat::FromAxisAngle({0, 0, 1}, World.Absolute.RotationRad);
        }
        Proxy.Scale = {World.Absolute.Scale.X, World.Absolute.Scale.Y, 1};
    }
    else if constexpr (Dim == ESpaceDimType::Space2_5D)
    {
        if (!std::isfinite(World.Absolute.YawRad)) { return false; }
        Proxy.RelativePosition = World.RelativePosition;
        if (World.Absolute.YawRad != 0)
        {
            Proxy.Rotation = FQuat::FromAxisAngle({0, 0, 1}, World.Absolute.YawRad);
        }
        Proxy.Scale = World.Absolute.Scale;
        Proxy.SortingLayer = World.Absolute.FloorLayer;
    }
    else
    {
        Proxy.RelativePosition = World.RelativePosition;
        Proxy.Rotation = World.Absolute.Rotation;
        Proxy.Scale = World.Absolute.Scale;
    }
    return true;
}

// Use the payload list for registration, scheduler claims and extraction alike.
template <ESpaceDimType Dim, class Payload>
struct TRenderBindings;

template <ESpaceDimType Dim, class... Ts>
struct TRenderBindings<Dim, std::variant<Ts...>>
{
    using FWorld = TWorldTransformComponent<Dim>;
    using FKindMask = std::bitset<sizeof...(Ts)>;

    struct FBinding
    {
        FKindMask ActiveKinds{};
        bool bQueued = false;
        std::shared_ptr<const FSkinPalette> Palette;
    };
    struct FCandidate
    {
        FEntity Entity;
        FBinding* Binding;
        FKindMask NextKinds{};
        std::size_t SkinIndex = FRenderProxyChange::Missing;
    };
    struct FColumns
    {
        FColumns(const IECSRegistry& Reg, FEntity Entity) noexcept
            : Bounds(Reg.HasComponent<FSceneBoundsComponent>(Entity))
            , Sort(Reg.HasComponent<FRenderSortComponent>(Entity))
            , Proxies{Reg.HasComponent<TRenderComponent<Ts>>(Entity)...} {}

        bool Bounds;
        bool Sort;
        std::array<bool, sizeof...(Ts)> Proxies;
    };

    IECSRegistry* Registry = nullptr;
    TServiceLease<IRenderSceneService> Service;
    IRenderScene* Scene = nullptr;
    ISkeletalPoseSource* PoseSource = nullptr;
    std::size_t NewPalettes = 0;
    FMeshMaterialBindings* Materials = nullptr;
    std::unique_ptr<FMeshMaterialBindings> LocalMaterials;
    std::uint64_t Version = 0;
    std::uint64_t Visibility = 0;
    std::uint64_t Cursor = 0;

    std::unordered_map<FEntity, FBinding, FEntityHasher> Bindings;
    std::vector<FCandidate> Pending;
    std::vector<FEntityChunkView> Chunks;
    std::vector<FEcsLifecycleEvent> Events;
    std::vector<FRenderProxy> Upserts;
    std::vector<FRenderProxyKey> Removals;

    ~TRenderBindings()
    {
        if (Scene) { Service->DestroyScene(Scene); }
    }

    bool Open(const FGameplayContext& Context)
    {
        Service = Context.Services->Acquire<IRenderSceneService>();
        Registry = Context.Registry;
        if (!Service || !Registry->RegisterComponent<FWorld>()
            || !Registry->RegisterComponent<FSceneBoundsComponent>()
            || !Registry->RegisterComponent<FRenderSortComponent>()
            || !(Registry->RegisterComponent<TRenderComponent<Ts>>() && ...)) { return false; }
        Scene = Service->CreateScene(Dim);
        if (!Scene) { return false; }
        if (auto* Host = Context.Submodules)
        {
            if (!Host->IsRegistered<FMeshMaterialBindings>()
                && !Host->RegisterLazyType<FMeshMaterialBindings>()) { return false; }
            Materials = Host->Require<FMeshMaterialBindings>();
        }
        else
        {
            // A directly driven feature has no host beyond this attachment.
            LocalMaterials = std::make_unique<FMeshMaterialBindings>();
            Materials = LocalMaterials.get();
        }
        return Materials != nullptr;
    }

    // Node addresses survive a rehash. No node is erased until Apply has finished.
    FCandidate& Queue(FEntity Entity)
    {
        auto [It, Added] = Bindings.try_emplace(Entity);
        auto& Binding = It->second;
        try { Pending.push_back({Entity, &Binding}); }
        catch (...) { if (Added) { Bindings.erase(It); } throw; }
        Binding.bQueued = true;
        return Pending.back();
    }

    template <CMeshComponent T>
    void ReconcileMaterials(const IECSRegistry& Reg, bool Rescan)
    {
        Materials->Prune<T>(Reg, Events, Rescan);
        // The normal extraction query excludes sleeping partitions and rows
        // without a transform. A mesh change there still retires old overrides.
        if (Rescan || !Materials->HasOverrides<T>()) { return; }
        const void* Required[] = {TypeToken<T>()};
        FChangeFilterDesc Filter{Required[0], Version, true};
        FEntityQueryDesc Query{};
        Query.WithAll = Required;
        Query.bIncludeInactive = true;
        Query.ChangedFilters = {&Filter, 1};
        Reg.QueryChunksConstRaw(Query, Chunks);
        for (const auto& Chunk : Chunks)
        {
            const auto Rows = Chunk.GetEntities();
            if (Rows.empty() || (Chunk.bActive && Reg.HasComponent<FWorld>(Rows.front()))) { continue; }
            for (const auto Entity : Rows)
            {
                (void)Materials->ReconcileInstance(Entity, Reg.GetComponentConst<T>(Entity));
            }
        }
    }

    bool CollectChanges(const IECSRegistry& Reg)
    {
        // Material edits stamp the owning component. Skip the column walk,
        // but still publish origin and history through Scene->Apply.
        if (Version && Version == Reg.GetComponentWriteVersion()) { return true; }
        bool Overflow = false;
        if ((!Bindings.empty() || !Materials->Empty()) && Cursor != Reg.GetLifecycleEventSequence())
        {
            auto ReadCursor = Cursor;
            Reg.ReadLifecycleEvents(ReadCursor, Events, nullptr, &Overflow);
        }

        if (!Materials->Empty())
        {
            const auto Reconcile = [&]<class C>()
            {
                if constexpr (CMeshComponent<C>) { ReconcileMaterials<C>(Reg, !Version || Overflow); }
            };
            (Reconcile.template operator()<TRenderComponent<Ts>>(), ...);
        }
        const void* Required[] = {TypeToken<FWorld>()};
        const void* Kinds[] = {TypeToken<TRenderComponent<Ts>>()...};
        FEntityQueryDesc Query{};
        Query.WithAll = Required;
        Query.WithAny = Kinds;
        const auto Collect = [&]
        {
            Reg.QueryChunksConstRaw(Query, Chunks);
            if (!Version)
            {
                std::size_t Count = 0;
                for (const auto& Chunk : Chunks) { Count += Chunk.Count(); }
                Bindings.reserve(Count);
                Pending.reserve(Count);
                Upserts.reserve(Count);
            }
            for (const auto& Chunk : Chunks)
            {
                const auto Rows = Chunk.GetEntities();
                if (Rows.empty()) { continue; }
                // Each query returns whole chunks and no structural edits can
                // intervene. The first row identifies an already visited chunk.
                const auto It = Bindings.find(Rows.front());
                if (It != Bindings.end() && It->second.bQueued) { continue; }
                const auto Worlds = Chunk.template ReadColumn<FWorld>();
                if (Worlds.size() != Rows.size()) { return false; }
                // Only the required column grants a span. The archetype tells
                // us which optional columns need individual const lookups.
                const FColumns Columns(Reg, Rows.front());
                for (std::size_t I = 0; I < Rows.size(); ++I)
                {
                    if (!Extract(Reg, Queue(Rows[I]), Worlds[I], Columns)) { return false; }
                }
            }
            return true;
        };
        if (!Version || Overflow)
        {
            if (!Collect()) { return false; }
            // Reconcile lost events against the complete active query.
            for (const auto& [Entity, Binding] : Bindings)
            {
                if (!Binding.bQueued) { Queue(Entity); }
            }
            return true;
        }

        // Multiple ECS change filters in one query mean intersection. Visit the
        // union instead, deduplicating entities even across structural changes.
        FChangeFilterDesc Filter{nullptr, Version, true};
        Query.ChangedFilters = {&Filter, 1};
        const void* Sources[] = {TypeToken<FWorld>(), TypeToken<FSceneBoundsComponent>(),
            TypeToken<FRenderSortComponent>(), TypeToken<TRenderComponent<Ts>>()...};
        for (auto Type : Sources)
        {
            Filter.TypeId = Type;
            if (!Collect()) { return false; }
        }
        if (PoseSource)
        {
            // Animation-only changes affect exactly the skeletal mesh chunks.
            const void* Skin[] = {TypeToken<FSkeletalMeshComponent>()};
            Query.WithAny = Skin;
            Filter.TypeId = PoseSource->InputType();
            if (!Collect()) { return false; }
        }
        // Removing a column can eliminate the final query match. Read the
        // tick-boundary state, including remove/add within the same tick.
        for (const auto& Event : Events)
        {
            const auto Entity = Event.Entity;
            const auto It = Bindings.find(Entity);
            if (It == Bindings.end() || It->second.bQueued) { continue; }
            auto& Row = Queue(Entity);
            const auto* World = Reg.GetComponentConst<FWorld>(Entity);
            if (World && Reg.IsPartitionGroupActive(Reg.GetEntityPartitionGroup(Entity))
                && !Extract(Reg, Row, *World, FColumns(Reg, Entity))) { return false; }
        }
        if (Visibility != Reg.GetVisibilityVersion())
        {
            for (const auto& [Entity, Binding] : Bindings)
            {
                if (!Binding.bQueued && !Reg.IsPartitionGroupActive(Reg.GetEntityPartitionGroup(Entity)))
                {
                    Queue(Entity);
                }
            }
        }
        return true;
    }

    bool Extract(const IECSRegistry& Reg, FCandidate& Row, const FWorld& World, const FColumns& Columns)
    {
        const auto Entity = Row.Entity;
        FRenderProxy Proxy{};
        Proxy.Object = Entity.Pack();
        const bool Valid = SetTransform(Proxy, World);
        const auto* Bounds = Columns.Bounds ? Reg.GetComponentConst<FSceneBoundsComponent>(Entity) : nullptr;
        Proxy.RelativeWorldAabb = Bounds ? Bounds->RelativeWorldAabb
            : FAabb3{Proxy.RelativePosition, Proxy.RelativePosition};
        if (const auto* Sort = Columns.Sort ? Reg.GetComponentConst<FRenderSortComponent>(Entity) : nullptr)
        {
            Proxy.SortingLayer = Sort->SortingLayer;
            Proxy.OrderInLayer = Sort->OrderInLayer;
        }
        const auto Add = [&]<class T>(const TRenderComponent<T>* Component)
        {
            if (!Component) { return true; }
            if constexpr (CMeshComponent<TRenderComponent<T>>)
            {
                auto Overrides = Materials->ReconcileInstance(Entity, Component);
                if (!Component->VisibilityMask) { return true; }
                auto& Mesh = Proxy.Payload.emplace<T>();
                Mesh.Mesh = Component->Mesh;
                Mesh.OverrideMaterials = std::move(Overrides);
                Mesh.Lod = Component->Lod;
                if constexpr (std::same_as<T, FSkeletalMeshProxy>)
                {
                    Mesh.Pose = Component->Pose;
                    Mesh.PoseRevision = Component->PoseRevision;
                    if (Component->AnimationSkeleton.IsValid())
                    {
                        if (!PoseSource || Mesh.Pose.IsValid() || Mesh.PoseRevision
                            || !PoseSource->Resolve(Reg, Entity, Component->AnimationSkeleton,
                                Row.Binding->Palette, Mesh)) { return false; }
                        if (Mesh.Palette)
                        {
                            Row.SkinIndex = Upserts.size();
                            if (Mesh.Palette != Row.Binding->Palette) { ++NewPalettes; }
                        }
                    }
                }
                else if constexpr (std::derived_from<T, FInstancedStaticMeshProxy>)
                {
                    Mesh.Instances = Component->Instances;
                }
                else if constexpr (std::same_as<T, FDynamicMeshProxy>)
                {
                    Mesh.GeometryRevision = Component->GeometryRevision;
                }
                else if constexpr (std::same_as<T, FSplineMeshProxy>)
                {
                    Mesh.Segment = Component->Segment;
                }
                else if constexpr (std::same_as<T, FHLODProxy>)
                {
                    Mesh.Cluster = Component->Cluster;
                    Mesh.Layer = Component->Layer;
                }
            }
            else
            {
                if (!Component->VisibilityMask) { return true; }
                Proxy.Payload = Component->Proxy;
            }
            if (!Valid) { return false; }
            Proxy.VisibilityMask = Component->VisibilityMask;
            Proxy.Intent = Component->Intent;
            Row.NextKinds.set(Proxy.Payload.index());
            Upserts.push_back(Proxy);
            return true;
        };
        std::size_t Column = 0;
        return (Add(Columns.Proxies[Column++] ? Reg.GetComponentConst<TRenderComponent<Ts>>(Entity)
            : nullptr) && ...);
    }

    // Roll back provisional nodes on allocation errors and rejected scene updates.
    // Commit never allocates after publication. Retain scratch capacity, no ECS views.
    void Finish(bool Accepted) noexcept
    {
        for (auto& Row : Pending)
        {
            auto& Binding = *Row.Binding;
            Binding.bQueued = false;
            if (Accepted)
            {
                Binding.ActiveKinds = Row.NextKinds;
                if (Row.SkinIndex != FRenderProxyChange::Missing)
                {
                    Binding.Palette = std::move(std::get<FSkeletalMeshProxy>(Upserts[Row.SkinIndex].Payload).Palette);
                }
                else { Binding.Palette.reset(); }
            }
            if (Binding.ActiveKinds.none()) { Bindings.erase(Row.Entity); }
        }
        Pending.clear();
        Chunks.clear();
        Events.clear();
        Upserts.clear();
        Removals.clear();
        NewPalettes = 0;
    }

    bool Update(const FGameplayTickContext& Context, FRenderFeatureStats& Stats)
    {
        if (!Context.Synchronize<FWorld, FSceneBoundsComponent, FRenderSortComponent,
            TRenderComponent<Ts>...>()) { return false; }
        if (PoseSource)
        {
            const void* Input[] = {PoseSource->InputType()};
            if (!Context.SynchronizeColumns(Input)) { return false; }
        }
        try
        {
            if (!CollectChanges(*Registry)) { Finish(false); return false; }
            for (auto& Row : Pending)
            {
                const auto Lost = Row.Binding->ActiveKinds & ~Row.NextKinds;
                if (Lost.none()) { continue; }
                for (std::size_t Kind = 0; Kind < sizeof...(Ts); ++Kind)
                {
                    if (Lost[Kind])
                    {
                        Removals.push_back({Row.Entity.Pack(), static_cast<ERenderProxyKind>(Kind)});
                    }
                }
            }
        }
        catch (...) { Finish(false); throw; }

        const bool Accepted = Scene->Apply({Context.Origin, Upserts, Removals});
        if (Accepted)
        {
            Stats = {Pending.size(), Upserts.size(), Removals.size(), NewPalettes};
            Version = Registry->GetComponentWriteVersion();
            Visibility = Registry->GetVisibilityVersion();
            Cursor = Registry->GetLifecycleEventSequence();
        }
        Finish(Accepted);
        return Accepted;
    }
};
} // namespace

template <ESpaceDimType Dim>
struct TRenderFeature<Dim>::FState : TRenderBindings<Dim, FRenderProxyPayload> {};

template <ESpaceDimType Dim>
TRenderFeature<Dim>::TRenderFeature() noexcept = default;

template <ESpaceDimType Dim>
TRenderFeature<Dim>::TRenderFeature(std::unique_ptr<ISkeletalPoseSource> Source) noexcept
    : PoseSource(std::move(Source))
{
    if (PoseSource) { Inputs[1] = {PoseSource->ProducerKey(), true}; }
}

template <ESpaceDimType Dim>
TRenderFeature<Dim>::~TRenderFeature() = default;

template <ESpaceDimType Dim>
bool TRenderFeature<Dim>::OnAttach(const FGameplayContext& Context)
{
    if (State || Context.Dimension != Dim || !Context.Registry || !Context.Services) { return false; }
    auto NewState = std::make_unique<FState>();
    NewState->PoseSource = PoseSource.get();
    if (!NewState->Open(Context)) { return false; }
    State = std::move(NewState);
    return true;
}

template <ESpaceDimType Dim>
void TRenderFeature<Dim>::OnTick(const FGameplayTickContext& Context)
{
    if (!State || Context.Dimension != Dim || Context.Registry != State->Registry
        || !State->Update(Context, Stats)) { Context.Fail(); }
}

template <ESpaceDimType Dim>
FMeshMaterialOverrides TRenderFeature<Dim>::ReadMaterials(FEntity Entity, FMeshComponentKind Kind) const noexcept
{
    if (!State) { return {}; }
    const auto& Reg = *State->Registry;
    return std::visit([&]<class T>(std::type_identity<T>)
    {
        return State->Materials->Read(Entity, Reg.template GetComponentConst<T>(Entity));
    }, Kind);
}

template <ESpaceDimType Dim>
bool TRenderFeature<Dim>::WriteMaterials(FEntity Entity, FMeshComponentKind Kind,
                                        const FMeshMaterialOverrides& Values) noexcept
{
    if (!State) { return false; }
    auto& Reg = *State->Registry;
    return std::visit([&]<class T>(std::type_identity<T>)
    {
        return State->Materials->template Write<T>(Reg, Entity, Values);
    }, Kind);
}

template <ESpaceDimType Dim>
FRenderSceneSnapshot TRenderFeature<Dim>::Snapshot() const noexcept
{
    return State ? State->Scene->Snapshot() : nullptr;
}

template <ESpaceDimType Dim>
void TRenderFeature<Dim>::OnDetach(const FGameplayContext& Context) noexcept
{
    if (!State || Context.Registry != State->Registry) { return; }
    State.reset();
    Stats = {};
}

template class TRenderFeature<ESpaceDimType::Space2D>;
template class TRenderFeature<ESpaceDimType::Space2_5D>;
template class TRenderFeature<ESpaceDimType::Space3D>;
} // namespace Maho::Gameplay
