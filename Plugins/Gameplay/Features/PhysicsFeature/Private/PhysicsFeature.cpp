// Copyright (c) 2026 Maho Engine contributors.
#include <PhysicsFeature/PhysicsFeature.h>

#include <Core/Diagnostics/Fatal.h>
#include <SceneComponent/SceneComponents.h>

#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace Maho
{
namespace
{
FPhysicsBodyDesc Describe(FEntity Entity, const FRigidBodyComponent& Body, const FColliderComponent& Collider)
{
    FPhysicsBodyDesc D{};
    D.State.LinearVelocity = Body.LinearVelocity;
    D.State.AngularVelocity = Body.AngularVelocity;
    D.Motion = Body.Motion;
    D.Mass = Body.Mass;
    D.GravityScale = Body.GravityScale;
    D.LinearDamping = Body.LinearDamping;
    D.AngularDamping = Body.AngularDamping;
    D.bLockRotation = Body.bLockRotation;
    D.Shape = Collider.Shape;
    D.Radius = Collider.Radius;
    D.HalfExtent = Collider.HalfExtent;
    D.Restitution = Collider.Restitution;
    D.Friction = Collider.Friction;
    D.bSensor = Collider.bSensor;
    D.Layer = Collider.Layer;
    D.CollidesWith = Collider.CollidesWith;
    D.UserData = Entity.Pack();
    return D;
}

template <ESpaceDimType Dim>
bool ReadPose(FPhysicsBodyState& State, const TLocalTransformComponent<Dim>& Local, const FVec3d& Origin)
{
    const auto& T = Local.Value;
    auto Relative = TSpaceTraits<Dim>::GetAbsolutePosition3d(T) - Origin;
    if constexpr (Dim == ESpaceDimType::Space2D) { Relative.Z = 0; }
    constexpr auto Limit = std::numeric_limits<float>::max();
    if (!Relative.IsFinite() || std::abs(Relative.X) > Limit || std::abs(Relative.Y) > Limit
        || std::abs(Relative.Z) > Limit) { return false; }
    State.Position = Relative.ToFloat();
    if constexpr (Dim == ESpaceDimType::Space3D) { State.Rotation = T.Rotation; }
    else if constexpr (Dim == ESpaceDimType::Space2_5D) { State.Rotation = FQuat::FromAxisAngle({0, 0, 1}, T.YawRad); }
    else { State.Rotation = FQuat::FromAxisAngle({0, 0, 1}, T.RotationRad); }
    return true;
}

template <ESpaceDimType Dim>
void WritePose(TLocalTransformComponent<Dim>& Local, const FPhysicsBodyState& State,
               const FVec3d& Origin, bool Moved, bool Rotated)
{
    auto& T = Local.Value;
    const auto Position = Origin + FVec3d::FromFloat(State.Position);
    const auto& Q = State.Rotation;
    if constexpr (Dim == ESpaceDimType::Space3D)
    {
        if (Moved) { T.Position = Position; }
        if (Rotated) { T.Rotation = Q; }
    }
    else
    {
        const float Yaw = std::atan2(2.f * (Q.W * Q.Z + Q.X * Q.Y), 1.f - 2.f * (Q.Y * Q.Y + Q.Z * Q.Z));
        if constexpr (Dim == ESpaceDimType::Space2_5D)
        {
            if (Moved) { T.PlanarPosition = Position.XY(); T.Elevation = Position.Z; }
            if (Rotated) { T.YawRad = Yaw; }
        }
        else
        {
            if (Moved) { T.Position = Position.XY(); }
            if (Rotated) { T.RotationRad = Yaw; }
        }
    }
}

template <typename T>
bool Changed(FEntityQueryBuilder Query, std::uint64_t Version)
{
    return Query.WithChangedSinceVersion<T>(Version).ChunkCount() != 0;
}
} // namespace

bool FPhysicsFeature::OnAttach(const FGameplayContext& Context)
{
    if (World || !Context.Services || !Context.Registry) { return false; }
    auto Lease = GetPhysicsService(*Context.Services);
    if (!Lease) { return false; }
    auto& Reg = *Context.Registry;
    if (!Reg.RegisterComponent<FRigidBodyComponent>() || !Reg.RegisterComponent<FColliderComponent>()
        || !Reg.RegisterComponent<FHierarchyComponent>()) { return false; }
    FComponentTypeDesc Local{};
    switch (Context.Dimension)
    {
    case ESpaceDimType::Space2D: Local = MakeComponentDesc<FLocalTransform2DComponent>(); break;
    case ESpaceDimType::Space2_5D: Local = MakeComponentDesc<FLocalTransform2_5DComponent>(); break;
    case ESpaceDimType::Space3D: Local = MakeComponentDesc<FLocalTransform3DComponent>(); break;
    default: return false;
    }
    if (!Reg.RegisterComponentRaw(Local)) { return false; }

    const std::string Name = std::string(Context.WorldName) + ".Physics";
    FPhysicsWorldDesc Desc{};
    Desc.Dimension = Context.Dimension;
    Desc.Name = Name;
    Desc.FixedDeltaTime = Context.FixedDeltaTime;
    World = Lease->CreateWorld(Desc);
    if (!World) { return false; }
    Service = std::move(Lease);
    Registry = &Reg;
    LocalTransformType = Local.TypeId;
    return true;
}

void FPhysicsFeature::OnDetach(const FGameplayContext&) noexcept
{
    Bodies.clear();
    if (World && !Service->DestroyWorld(World)) { ReportError("Physics feature could not release its world"); }
    World = nullptr;
    Registry = nullptr;
    LocalTransformType = nullptr;
    Service.Reset();
    LastVersion = 0;
    bHasMovingBodies = false;
}

bool FPhysicsFeature::OnOriginShift(const FVec3d& Delta) noexcept
{
    LastVersion = 0;
    return World && World->ShiftOrigin(Delta);
}

FPhysicsBodyHandle FPhysicsFeature::GetBody(FEntity Entity) const noexcept
{
    const auto It = Bodies.find(Entity);
    if (It == Bodies.end() || !Registry->HasComponentRaw(Entity, LocalTransformType)
        || !Registry->HasComponent<FRigidBodyComponent>(Entity)
        || !Registry->HasComponent<FColliderComponent>(Entity)
        || !Registry->IsPartitionGroupActive(Registry->GetEntityPartitionGroup(Entity))) { return {}; }
    return It->second.Handle;
}

template <ESpaceDimType Dim>
bool FPhysicsFeature::Sync(const FGameplayTickContext& Context, bool bStep)
{
    using FLocal = TLocalTransformComponent<Dim>;
    if (!Context.Synchronize<FLocal, FHierarchyComponent, FRigidBodyComponent, FColliderComponent>()) { return false; }

    const auto& Source = std::as_const(*Registry);
    auto Query = Source.Query();
    Query.WithAll<FLocal, FRigidBodyComponent, FColliderComponent>();
    std::vector<FEntityChunkView> Chunks;
    Query.CollectChunks(Chunks);
    std::size_t Active = 0;
    for (const auto& Chunk : Chunks) { Active += Chunk.EntityCount; }
    // Reactivation marks the chunk columns, while deactivation can only reduce the active count.
    if (Active != Bodies.size() || !LastVersion || Changed<FLocal>(Query, LastVersion)
        || Changed<FRigidBodyComponent>(Query, LastVersion) || Changed<FColliderComponent>(Query, LastVersion)
        || Changed<FHierarchyComponent>(Query, LastVersion))
    {
        // Retire the old partition before allocating its replacement. The backend can reuse
        // slots even when a streaming update exchanges two equally sized populations.
        if (!Bodies.empty())
        {
            for (const auto& Chunk : Chunks)
            {
                for (const auto Entity : Chunk.GetEntities())
                {
                    auto It = Bodies.find(Entity);
                    if (It != Bodies.end()) { It->second.bSeen = true; }
                }
            }
            for (auto It = Bodies.begin(); It != Bodies.end(); )
            {
                if (!It->second.bSeen)
                {
                    if (!World->DestroyBody(It->second.Handle)) { return false; }
                    It = Bodies.erase(It);
                }
                else { It->second.bSeen = false; ++It; }
            }
        }
        bool Valid = true;
        bHasMovingBodies = false;
        Query.ForEach([&](FEntity E, const FLocal& Local, const FRigidBodyComponent& Body,
                         const FColliderComponent& Collider)
        {
            if (!Valid) { return; }
            const auto* H = Source.GetComponentConst<FHierarchyComponent>(E);
            if (H && H->Parent.IsValid()) { Valid = false; return; }

            auto& Binding = Bodies.try_emplace(E).first->second;
            auto Desc = Describe(E, Body, Collider);
            auto& State = Desc.State;
            if (!ReadPose(State, Local, Context.Origin)) { Valid = false; return; }
            auto Config = Body;
            Config.LinearVelocity = Binding.Body.LinearVelocity;
            Config.AngularVelocity = Binding.Body.AngularVelocity;
            const bool Replace = !Binding.Handle.IsValid() || Config != Binding.Body || Collider != Binding.Collider;
            const auto RequestedRotation = State.Rotation;
            // A rebase invalidates the old local frame even when an ECS edit happened to
            // move by precisely the origin delta. Read the new pose in the new frame.
            const bool Edit = !LastVersion || State.Position != Binding.Position
                || State.Rotation != Binding.Rotation || Body != Binding.Body;
            if ((Edit || Replace) && Binding.Handle.IsValid() && Body.Motion == Binding.Body.Motion
                && Body.Motion != EPhysicsMotion::Static)
            {
                // Impulses can arrive between fixed steps. Preserve backend state when an
                // unrelated field changes, including origin rebases and collider replacement.
                FPhysicsBodyState Current{};
                if (!World->GetBodyState(Binding.Handle, Current)) { Valid = false; return; }
                if (Body.LinearVelocity == Binding.Body.LinearVelocity) { State.LinearVelocity = Current.LinearVelocity; }
                if (!Body.bLockRotation && Body.AngularVelocity == Binding.Body.AngularVelocity)
                {
                    State.AngularVelocity = Current.AngularVelocity;
                }
                if (State.Rotation == Binding.Rotation) { State.Rotation = Current.Rotation; }
            }
            if (Replace)
            {
                const auto NewBody = World->CreateBody(Desc);
                if (!NewBody.IsValid()) { Valid = false; return; }
                if (Binding.Handle.IsValid() && !World->DestroyBody(Binding.Handle))
                {
                    (void)World->DestroyBody(NewBody);
                    Valid = false;
                    return;
                }
                Binding.Handle = NewBody;
            }
            else if (Edit)
            {
                if (!World->SetBodyState(Binding.Handle, State)) { Valid = false; return; }
            }
            Binding.Position = State.Position;
            Binding.Rotation = RequestedRotation;
            Binding.Body = Body;
            Binding.Collider = Collider;
            if (Body.Motion != EPhysicsMotion::Static) { bHasMovingBodies = true; }
        });
        if (!Valid) { return false; }
    }

    if (bStep && !World->Step(Context.StepDeltaTime)) { return false; }
    if (bStep && bHasMovingBodies)
    {
        for (auto& [E, Binding] : Bodies)
        {
            if (Binding.Body.Motion == EPhysicsMotion::Static) { continue; }
            FPhysicsBodyState State{};
            if (!World->GetBodyState(Binding.Handle, State)) { return false; }
            const bool Moved = State.Position != Binding.Position;
            const bool Rotated = State.Rotation != Binding.Rotation;
            if (Moved || Rotated)
            {
                auto* Local = Registry->GetComponent<FLocal>(E);
                if (!Local) { return false; }
                WritePose(*Local, State, Context.Origin, Moved, Rotated);
                // Cache only the pose expressible in the ECS dimension (2.5D exposes yaw).
                FPhysicsBodyState Published{};
                if (!ReadPose(Published, *Local, Context.Origin)) { return false; }
                Binding.Position = Published.Position;
                Binding.Rotation = Published.Rotation;
            }
            if (State.LinearVelocity != Binding.Body.LinearVelocity || State.AngularVelocity != Binding.Body.AngularVelocity)
            {
                auto* Body = Registry->GetComponent<FRigidBodyComponent>(E);
                if (!Body) { return false; }
                Body->LinearVelocity = State.LinearVelocity;
                Body->AngularVelocity = State.AngularVelocity;
                Binding.Body = *Body;
            }
        }
    }
    LastVersion = Source.GetWriteVersion();
    return true;
}

void FPhysicsFeature::Run(const FGameplayTickContext& Context, bool bStep)
{
    bool Success = false;
    try
    {
        switch (World->GetDimension())
        {
        case ESpaceDimType::Space2D: Success = Sync<ESpaceDimType::Space2D>(Context, bStep); break;
        case ESpaceDimType::Space2_5D: Success = Sync<ESpaceDimType::Space2_5D>(Context, bStep); break;
        case ESpaceDimType::Space3D: Success = Sync<ESpaceDimType::Space3D>(Context, bStep); break;
        }
    }
    catch (...) { Success = false; }
    if (!Success) { Context.Fail(); }
}

void FPhysicsFeature::OnFixedTick(const FGameplayTickContext& Context)
{
    Run(Context, true);
}

void FPhysicsFeature::OnTick(const FGameplayTickContext& Context)
{
    if (!Context.Clock->FixedStepCount) { Run(Context, false); }
}

} // namespace Maho
