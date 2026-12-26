// Copyright (c) 2026 Maho Engine contributors.
#include <NavigationFeature/NavigationFeature.h>

#include <Core/Diagnostics/Fatal.h>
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
    LocalTransformType = Local.TypeId;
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
    LocalTransformType = nullptr;
    Service.Reset();
    LastVersion = 0;
    LastRevision = 0;
    LastQueryCount = 0;
}

bool FNavigationFeature::OnOriginShift(const FVec3d& Delta) noexcept
{
    try { return World && World->ShiftOrigin(Delta); }
    catch (...) { return false; }
}

const FNavPathResult* FNavigationFeature::GetPath(FEntity Entity) const
{
    const auto It = Requests.find(Entity);
    if (It == Requests.end() || !Registry->HasComponentRaw(Entity, LocalTransformType)
        || !Registry->HasComponent<FNavAgentComponent>(Entity)
        || !Registry->IsPartitionGroupActive(Registry->GetEntityPartitionGroup(Entity))
        || World->GetRevision() != It->second.Path.Revision) { return nullptr; }
    return &It->second.Path;
}

template <ESpaceDimType Dim>
bool FNavigationFeature::Sync(const FGameplayTickContext& Context)
{
    using FLocal = TLocalTransformComponent<Dim>;
    if (!Context.Synchronize<FLocal, FHierarchyComponent, FNavAgentComponent>()) { return false; }
    const auto& Source = std::as_const(*Registry);
    auto Query = Source.Query();
    Query.WithAll<FLocal, FNavAgentComponent>();
    const auto Revision = World->GetRevision();
    std::vector<FEntityChunkView> Chunks;
    Query.CollectChunks(Chunks);
    std::size_t Active = 0;
    for (const auto& Chunk : Chunks) { Active += Chunk.EntityCount; }
    if (LastVersion && Revision == LastRevision && Active == Requests.size()
        && !FEntityQueryBuilder(Query).WithChangedSinceVersion<FLocal>(LastVersion).ChunkCount()
        && !FEntityQueryBuilder(Query).WithChangedSinceVersion<FNavAgentComponent>(LastVersion).ChunkCount()
        && !FEntityQueryBuilder(Query).WithChangedSinceVersion<FHierarchyComponent>(LastVersion).ChunkCount())
    {
        return true;
    }

    // Free old waypoint storage before querying a newly active partition.
    if (!Requests.empty())
    {
        for (const auto& Chunk : Chunks)
        {
            for (const auto Entity : Chunk.GetEntities())
            {
                auto It = Requests.find(Entity);
                if (It != Requests.end()) { It->second.bSeen = true; }
            }
        }
        for (auto It = Requests.begin(); It != Requests.end(); )
        {
            if (!It->second.bSeen) { It = Requests.erase(It); }
            else { It->second.bSeen = false; ++It; }
        }
    }

    FVec3d Origin = Context.Origin;
    if constexpr (Dim == ESpaceDimType::Space2D) { Origin.Z = 0; }
    bool Valid = true;
    Query.ForEach([&](FEntity E, const FLocal& Local, const FNavAgentComponent& Agent)
    {
        if (!Valid) { return; }
        const auto* H = Source.GetComponentConst<FHierarchyComponent>(E);
        if (H && H->Parent.IsValid()) { Valid = false; return; }

        const auto Start = TSpaceTraits<Dim>::GetAbsolutePosition3d(Local.Value);
        auto [It, Added] = Requests.try_emplace(E);
        auto& Request = It->second;
        if (Added || Request.Path.Revision != Revision || Request.Start != Start || Request.Goal != Agent.Goal
            || Request.AreaMask != Agent.AreaMask || Request.RequestId != Agent.RequestId)
        {
            FNavQueryFilter Filter;
            Filter.AreaMask = Agent.AreaMask;
            ++LastQueryCount;
            const auto Status = World->FindPathFiltered(Start - Origin, Agent.Goal - Origin, Filter, Request.Path);
            if (Status == ENavResult::ResourceFailure) { Valid = false; return; }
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
            if (!Output) { Valid = false; return; }
            Output->Status = Path.Status;
            Output->Cost = Path.Cost;
            Output->WaypointCount = static_cast<std::uint32_t>(Path.Waypoints.size());
        }
    });
    if (!Valid) { return false; }
    LastVersion = Source.GetWriteVersion();
    LastRevision = Revision;
    return true;
}

void FNavigationFeature::OnTick(const FGameplayTickContext& Context)
{
    LastQueryCount = 0;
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
    if (!Success) { Context.Fail(); }
}

} // namespace Maho
