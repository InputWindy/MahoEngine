// Copyright (c) 2026 Maho Engine contributors.
#include <NavigationFeature/NavigationFeature.h>

#include <Core/Diagnostics/Fatal.h>
#include <GameplayFramework/ComponentChanges.h>
#include <SceneComponent/SceneComponents.h>

#include <string>
#include <utility>
#include <vector>

namespace Maho
{

bool FNavigationFeature::OnAttach(const FGameplayContext& Context)
{
    if (World || !Context.Services || !Context.Registry) { return false; }
    auto Lease = GetNavigationService(*Context.Services);
    if (!Lease) { return false; }
    auto& Reg = *Context.Registry;
    if (!Reg.RegisterComponent<FNavAgentComponent>() || !Reg.RegisterComponent<FHierarchyComponent>()) { return false; }
    FComponentTypeDesc Local{};
    switch (Context.Dimension)
    {
    case ESpaceDimType::Space2D: Local = MakeComponentDesc<FLocalTransform2DComponent>(); break;
    case ESpaceDimType::Space2_5D: Local = MakeComponentDesc<FLocalTransform2_5DComponent>(); break;
    case ESpaceDimType::Space3D: Local = MakeComponentDesc<FLocalTransform3DComponent>(); break;
    default: return false;
    }
    if (!Reg.RegisterComponentRaw(Local)) { return false; }

    const std::string Name = std::string(Context.WorldName) + ".Navigation";
    FNavWorldDesc Desc{};
    Desc.Dimension = Context.Dimension;
    Desc.Name = Name;
    try { World = Lease->CreateWorld(Desc); }
    catch (...) { return false; }
    if (!World) { return false; }
    Service = std::move(Lease);
    Registry = &Reg;
    return true;
}

void FNavigationFeature::OnDetach(const FGameplayContext&) noexcept
{
    Requests.clear();
    if (World)
    {
        try
        {
            if (!Service->DestroyWorld(World)) { ReportError("Navigation feature could not release its world"); }
        }
        catch (...) { ReportError("Navigation service threw while destroying its world"); }
    }
    World = nullptr;
    Registry = nullptr;
    Published = false;
    Service.Reset();
    LastVersion = 0;
    LastRevision = 0;
    LastVisibility = Lifecycle = 0;
    LastCandidates = 0;
    LastQueryCount = 0;
}

bool FNavigationFeature::OnOriginShift(const FVec3d& Delta) noexcept
{
    try { return World && World->ShiftOrigin(Delta); }
    catch (...) { return false; }
}

const FNavPathResult* FNavigationFeature::GetPath(FEntity Entity) const
{
    const auto* Sample = ReadPath(Entity, true);
    return Sample ? &Sample->Path : nullptr;
}

const FNavPathSample* FNavigationFeature::GetLastPath(FEntity Entity) const
{
    return ReadPath(Entity, false);
}

const FNavPathSample* FNavigationFeature::ReadPath(FEntity Entity, bool RequireCurrent) const
{
    if (!Published) { return nullptr; }
    const auto It = Requests.find(Entity);
    if (It == Requests.end()) { return nullptr; }
    const auto& Sample = It->second;
    const auto* Agent = Registry->GetComponentConst<FNavAgentComponent>(Entity);
    if (!Agent || !Registry->IsPartitionGroupActive(Registry->GetEntityPartitionGroup(Entity))
        || World->GetRevision() != Sample.Path.Revision) { return nullptr; }
    const auto* Hierarchy = Registry->GetComponentConst<FHierarchyComponent>(Entity);
    if (Hierarchy && Hierarchy->Parent.IsValid()) { return nullptr; }
    const auto Read = [&]<ESpaceDimType Dim>() -> const FNavPathSample*
    {
        const auto* Local = Registry->GetComponentConst<TLocalTransformComponent<Dim>>(Entity);
        if (!Local || (RequireCurrent && !Sample.Matches(TSpaceTraits<Dim>::GetAbsolutePosition3d(Local->Value), *Agent)))
        {
            return nullptr;
        }
        return &Sample;
    };
    switch (World->GetDimension())
    {
    case ESpaceDimType::Space2D: return Read.operator()<ESpaceDimType::Space2D>();
    case ESpaceDimType::Space2_5D: return Read.operator()<ESpaceDimType::Space2_5D>();
    case ESpaceDimType::Space3D: return Read.operator()<ESpaceDimType::Space3D>();
    }
    return nullptr;
}

template <ESpaceDimType Dim>
bool FNavigationFeature::Sync(const FGameplayTickContext& Context)
{
    using FLocal = TLocalTransformComponent<Dim>;
    if (!Context.Synchronize<FLocal, FHierarchyComponent, FNavAgentComponent>()) { return false; }
    const auto& Source = std::as_const(*Registry);
    const auto Revision = World->GetRevision();
    bool Full = !LastVersion || LastVisibility != Source.GetVisibilityVersion();
    if (!Detail::RetireBindings<FLocal, FNavAgentComponent>(Source, Lifecycle, Full, Requests,
        [](FNavPathSample&) { return true; })) { return false; }
    // A new surface, obstruction or origin can change the best route even when
    // the edited region does not intersect any segment of the old route.
    Full |= LastRevision != Revision;
    if (!Full && LastVersion == Source.GetComponentWriteVersion()) { return true; }
    auto Query = Source.Query();
    Query.WithAll<FLocal, FNavAgentComponent>();
    std::vector<FEntityChunkView> Chunks;
    Detail::CollectChangedChunks<FLocal, FNavAgentComponent, FHierarchyComponent>(
        Query, LastRevision != Revision ? 0 : LastVersion, Requests.size(), Chunks);

    FVec3d Origin = Context.Origin;
    if constexpr (Dim == ESpaceDimType::Space2D) { Origin.Z = 0; }
    const auto Apply = [&](FEntity E, const FLocal& Local, const FNavAgentComponent& Agent)
    {
        const auto* H = Source.GetComponentConst<FHierarchyComponent>(E);
        if (H && H->Parent.IsValid()) { return false; }

        const auto Start = TSpaceTraits<Dim>::GetAbsolutePosition3d(Local.Value);
        auto [It, Added] = Requests.try_emplace(E);
        auto& Request = It->second;
        if (Added || Request.Path.Revision != Revision || !Request.Matches(Start, Agent))
        {
            FNavQueryFilter Filter;
            Filter.AreaMask = Agent.AreaMask;
            ++LastQueryCount;
            const auto Status = World->FindPathFiltered(Start - Origin, Agent.Goal - Origin, Filter, Request.Path);
            if (Status == ENavResult::ResourceFailure) { return false; }
            // Retain a route in the same absolute coordinate space as the owning ECS world.
            for (auto& Point : Request.Path.Waypoints) { Point += Origin; }
            Request.Start = Start;
            Request.Goal = Agent.Goal;
            Request.AreaMask = Agent.AreaMask;
            Request.RequestId = Agent.RequestId;
        }

        const auto& Path = Request.Path;
        if (Agent.Status != Path.Status || Agent.Cost != Path.Cost || Agent.WaypointCount != Path.Waypoints.size())
        {
            auto* Output = Registry->GetComponent<FNavAgentComponent>(E);
            if (!Output) { return false; }
            Output->Status = Path.Status;
            Output->Cost = Path.Cost;
            Output->WaypointCount = static_cast<std::uint32_t>(Path.Waypoints.size());
        }
        return true;
    };
    for (const auto& Chunk : Chunks)
    {
        const auto Entities = Chunk.GetEntities();
        const auto Locals = Chunk.ReadColumn<FLocal>();
        const auto Agents = Chunk.ReadColumn<FNavAgentComponent>();
        LastCandidates += Entities.size();
        for (std::size_t I = 0; I < Entities.size(); ++I)
        {
            if (!Apply(Entities[I], Locals[I], Agents[I])) { return false; }
        }
    }
    LastVersion = Source.GetComponentWriteVersion();
    LastRevision = Revision;
    LastVisibility = Source.GetVisibilityVersion();
    Lifecycle = Source.GetLifecycleEventSequence();
    return true;
}

void FNavigationFeature::OnTick(const FGameplayTickContext& Context)
{
    Published = false;
    LastQueryCount = 0;
    LastCandidates = 0;
    bool Success = false;
    try
    {
        World->Update(Context.StepDeltaTime);
        switch (World->GetDimension())
        {
        case ESpaceDimType::Space2D: Success = Sync<ESpaceDimType::Space2D>(Context); break;
        case ESpaceDimType::Space2_5D: Success = Sync<ESpaceDimType::Space2_5D>(Context); break;
        case ESpaceDimType::Space3D: Success = Sync<ESpaceDimType::Space3D>(Context); break;
        }
    }
    catch (...) { Success = false; }
    Published = Success;
    if (!Success) { Context.Fail(); }
}

} // namespace Maho
