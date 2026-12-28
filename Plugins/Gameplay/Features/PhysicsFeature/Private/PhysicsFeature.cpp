// Copyright (c) 2026 Maho Engine contributors.
#include <PhysicsFeature/PhysicsFeature.h>

#include <Core/Diagnostics/Fatal.h>
#include <GameplayFramework/ComponentChanges.h>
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
FPhysicsBodyDesc Describe(FEntity Entity, const FRigidBodyConfig& Body, const FColliderComponent& Collider)
{
    FPhysicsBodyDesc D{};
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
FRigidBodyPose ReadPose(const TLocalTransformComponent<Dim>& Local)
{
    const auto& T = Local.Value;
    FRigidBodyPose Pose{};
    Pose.Position = TSpaceTraits<Dim>::GetAbsolutePosition3d(T);
    if constexpr (Dim == ESpaceDimType::Space3D) { Pose.Rotation = T.Rotation; }
    else if constexpr (Dim == ESpaceDimType::Space2_5D) { Pose.Rotation = FQuat::FromAxisAngle({0, 0, 1}, T.YawRad); }
    else { Pose.Rotation = FQuat::FromAxisAngle({0, 0, 1}, T.RotationRad); }
    return Pose;
}

template <ESpaceDimType Dim>
bool SetRelativePosition(FPhysicsBodyState& State, const FVec3d& Position, const FVec3d& Origin)
{
    auto Relative = Position - Origin;
    if constexpr (Dim == ESpaceDimType::Space2D) { Relative.Z = 0; }
    constexpr auto Limit = std::numeric_limits<float>::max();
    if (!Relative.IsFinite() || std::abs(Relative.X) > Limit || std::abs(Relative.Y) > Limit
        || std::abs(Relative.Z) > Limit) { return false; }
    State.Position = Relative.ToFloat();
    return true;
}

float ProjectYaw(const FQuat& Q) noexcept
{
    return std::atan2(2.f * (Q.W * Q.Z + Q.X * Q.Y), 1.f - 2.f * (Q.Y * Q.Y + Q.Z * Q.Z));
}

template <ESpaceDimType Dim>
void WritePose(TLocalTransformComponent<Dim>& Local, const FVec3d& Position, const FQuat& Q,
               bool Moved, bool Rotated)
{
    auto& T = Local.Value;
    if constexpr (Dim == ESpaceDimType::Space3D)
    {
        if (Moved) { T.Position = Position; }
        if (Rotated) { T.Rotation = Q; }
    }
    else
    {
        if constexpr (Dim == ESpaceDimType::Space2_5D)
        {
            if (Moved) { T.PlanarPosition = Position.XY(); T.Elevation = Position.Z; }
            if (Rotated) { T.YawRad = ProjectYaw(Q); }
        }
        else
        {
            if (Moved) { T.Position = Position.XY(); }
            if (Rotated) { T.RotationRad = ProjectYaw(Q); }
        }
    }
}

} // namespace

bool FPhysicsFeature::OnAttach(const FGameplayContext& Context)
{
    if (World || !Context.Services || !Context.Registry) { return false; }
    auto Lease = GetPhysicsService(*Context.Services);
    if (!Lease) { return false; }
    auto& Reg = *Context.Registry;
    if (!Reg.RegisterComponent<FRigidBodyComponent>() || !Reg.RegisterComponent<FRigidBodyInputComponent>()
        || !Reg.RegisterComponent<FColliderComponent>()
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
    Desc.OverlapEventCapacity = OverlapEventCapacity;
    World = Lease->CreateWorld(Desc);
    if (!World) { return false; }
    Service = std::move(Lease);
    Registry = &Reg;
    LocalTransformType = Local.TypeId;
    return true;
}

void FPhysicsFeature::OnDetach(const FGameplayContext&) noexcept
{
    Moving.clear();
    Bodies.clear();
    if (World && !Service->DestroyWorld(World)) { ReportError("Physics feature could not release its world"); }
    World = nullptr;
    Registry = nullptr;
    LocalTransformType = nullptr;
    Service.Reset();
    LastVersion = 0;
    LastVisibility = Lifecycle = 0;
    LastCandidates = LastReadbacks = 0;
}

void FPhysicsFeature::RemoveMoving(FBinding& Binding) noexcept
{
    if (Binding.MovingIndex == NotMoving) { return; }
    Moving[Binding.MovingIndex] = Moving.back();
    Moving.back()->second.MovingIndex = Binding.MovingIndex;
    Moving.pop_back();
    Binding.MovingIndex = NotMoving;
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
    if (!Context.Synchronize<FLocal, FHierarchyComponent, FRigidBodyComponent, FColliderComponent,
        FRigidBodyInputComponent>()) { return false; }

    const auto& Source = std::as_const(*Registry);
    bool Full = !LastVersion || LastVisibility != Source.GetVisibilityVersion();
    if (!Detail::RetireBindings<FLocal, FRigidBodyComponent, FColliderComponent>(Source, Lifecycle, Full, Bodies,
        [&](FBinding& Binding)
        {
            if (!World->DestroyBody(Binding.Handle)) { return false; }
            RemoveMoving(Binding);
            return true;
        })) { return false; }
    if (Full || LastVersion != Source.GetComponentWriteVersion())
    {
        auto Query = Source.Query();
        Query.WithAll<FLocal, FRigidBodyComponent, FColliderComponent>();
        std::vector<FEntityChunkView> Chunks;
        Detail::CollectChangedChunks<FLocal, FRigidBodyInputComponent, FRigidBodyComponent,
            FColliderComponent, FHierarchyComponent>(Query, LastVersion, Bodies.size(), Chunks);
        bool Valid = true;
        const auto Apply = [&](FEntity E, const FLocal& Local, const FRigidBodyComponent& Body,
                               const FColliderComponent& Collider)
        {
            const auto* H = Source.GetComponentConst<FHierarchyComponent>(E);
            if (H && H->Parent.IsValid()) { Valid = false; return; }
            // FromAxisAngle maps non-finite angles to identity. Reject them before
            // comparing a managed root against its last published rotation.
            if constexpr (Dim == ESpaceDimType::Space2D)
            {
                if (!std::isfinite(Local.Value.RotationRad)) { Valid = false; return; }
            }
            else if constexpr (Dim == ESpaceDimType::Space2_5D)
            {
                if (!std::isfinite(Local.Value.YawRad)) { Valid = false; return; }
            }

            auto& Entry = *Bodies.try_emplace(E).first;
            auto& Binding = Entry.second;
            const auto Pose = ReadPose(Local);
            const bool Bound = Binding.Handle.IsValid();
            // Compare in absolute coordinates, including while rebasing. Scale and floor
            // metadata remain editable. Only an input can teleport a bound physics root.
            if (Bound && Pose != Binding.PublishedPose) { Valid = false; return; }
            const auto* Input = Source.GetComponentConst<FRigidBodyInputComponent>(E);
            const bool Pending = Input && Input->IsPending();
            const bool Replace = !Bound || Body.Config != Binding.Body.Config || Collider != Binding.Collider;
            if (LastVersion && !Replace && !Pending
                && Binding.Body.LinearVelocity == Body.LinearVelocity
                && Binding.Body.AngularVelocity == Body.AngularVelocity) { return; }

            auto Desc = Describe(E, Body.Config, Collider);
            Desc.UserTag = EntityTag;
            auto& State = Desc.State;
            if (Bound)
            {
                // Use live velocity to preserve every impulse between syncs. A collider
                // replacement or rebase must also retain a volumetric 2.5D rotation.
                if (!World->GetBodyState(Binding.Handle, State)) { Valid = false; return; }
            }
            else
            {
                State.Rotation = Pose.Rotation;
                State.LinearVelocity = Body.LinearVelocity;
                State.AngularVelocity = Body.AngularVelocity;
            }
            if (Desc.Motion == EPhysicsMotion::Static) { State.LinearVelocity = {}; }
            if (Desc.bLockRotation || Desc.Motion == EPhysicsMotion::Static) { State.AngularVelocity = {}; }
            const auto* Target = Input && Input->Teleport ? &*Input->Teleport : nullptr;
            if (Target)
            {
                if constexpr (Dim == ESpaceDimType::Space2D)
                {
                    if (Target->Position.Z != 0) { Valid = false; return; }
                }
                if constexpr (Dim != ESpaceDimType::Space3D)
                {
                    if (Target->Rotation.X != 0 || Target->Rotation.Y != 0) { Valid = false; return; }
                }
                State.Rotation = Target->Rotation;
            }
            if (Input && Input->LinearVelocity) { State.LinearVelocity = *Input->LinearVelocity; }
            if (Input && Input->AngularVelocity) { State.AngularVelocity = *Input->AngularVelocity; }
            if (!SetRelativePosition<Dim>(State, Target ? Target->Position : Pose.Position, Context.Origin))
            {
                Valid = false;
                return;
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
                if (Desc.Motion == EPhysicsMotion::Static) { RemoveMoving(Binding); }
                else if (Binding.MovingIndex == NotMoving)
                {
                    Moving.push_back(&Entry);
                    Binding.MovingIndex = Moving.size() - 1;
                }
            }
            else if (!World->SetBodyState(Binding.Handle, State))
            {
                Valid = false;
                return;
            }
            // Consume only after acceptance. Publish the absolute target directly so
            // syncing a stationary body does not round-trip a double through the solver.
            Binding.PublishedPose = Pose;
            if (Target)
            {
                auto* Out = Registry->GetComponent<FLocal>(E);
                if (!Out) { Valid = false; return; }
                WritePose(*Out, Target->Position, State.Rotation.Normalized(), true, true);
                Binding.PublishedPose = ReadPose(*Out);
            }
            if (State.LinearVelocity != Body.LinearVelocity || State.AngularVelocity != Body.AngularVelocity)
            {
                auto* Out = Registry->GetComponent<FRigidBodyComponent>(E);
                if (!Out) { Valid = false; return; }
                Out->LinearVelocity = State.LinearVelocity;
                Out->AngularVelocity = State.AngularVelocity;
            }
            if (Pending)
            {
                auto* Accepted = Registry->GetComponent<FRigidBodyInputComponent>(E);
                if (!Accepted) { Valid = false; return; }
                *Accepted = {};
            }
            Binding.Position = State.Position;
            Binding.Body = Body;
            Binding.Collider = Collider;
        };
        for (const auto& Chunk : Chunks)
        {
            const auto Locals = Chunk.ReadColumn<FLocal>();
            const auto Rigids = Chunk.ReadColumn<FRigidBodyComponent>();
            const auto Colliders = Chunk.ReadColumn<FColliderComponent>();
            const auto Entities = Chunk.GetEntities();
            LastCandidates += Entities.size();
            for (std::size_t I = 0; I < Entities.size(); ++I)
            {
                Apply(Entities[I], Locals[I], Rigids[I], Colliders[I]);
                if (!Valid) { return false; }
            }
        }
    }

    if (bStep && !World->Step(Context.StepDeltaTime)) { return false; }
    if (bStep)
    {
        LastReadbacks += Moving.size();
        for (auto* Item : Moving)
        {
            auto& [E, Binding] = *Item;
            FPhysicsBodyState State{};
            if (!World->GetBodyState(Binding.Handle, State)) { return false; }
            const bool Moved = State.Position != Binding.Position;
            bool Rotated = State.Rotation != Binding.PublishedPose.Rotation;
            if constexpr (Dim != ESpaceDimType::Space3D)
            {
                // Quaternion sign and 2.5D tilt can differ indefinitely while the
                // public heading is stationary. Taking a writable column marks it dirty.
                if (Rotated && !Moved)
                {
                    const auto* Local = Source.GetComponentConst<FLocal>(E);
                    if (!Local) { return false; }
                    const float Yaw = ProjectYaw(State.Rotation);
                    if constexpr (Dim == ESpaceDimType::Space2D) { Rotated = Yaw != Local->Value.RotationRad; }
                    else { Rotated = Yaw != Local->Value.YawRad; }
                }
            }
            if (Moved || Rotated)
            {
                auto* Local = Registry->GetComponent<FLocal>(E);
                if (!Local) { return false; }
                WritePose(*Local, Context.Origin + FVec3d::FromFloat(State.Position), State.Rotation, Moved, Rotated);
                // Cache only the pose expressible in the ECS dimension (2.5D exposes yaw).
                Binding.Position = State.Position;
                Binding.PublishedPose = ReadPose(*Local);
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
    LastVersion = Source.GetComponentWriteVersion();
    LastVisibility = Source.GetVisibilityVersion();
    Lifecycle = Source.GetLifecycleEventSequence();
    return true;
}

void FPhysicsFeature::Run(const FGameplayTickContext& Context, bool bStep)
{
    if (Context.SubStepIndex == 0) { LastCandidates = LastReadbacks = 0; }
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
