// Copyright (c) 2026 Maho Engine contributors.
#include "PhysicsWorld.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Maho::PhysicsDetail
{
namespace
{
bool Finite(const FVec3& Value) noexcept { return std::isfinite(Value.LengthSq()); }
bool Positive(float Value) noexcept { return Value > 0 && std::isfinite(Value); }

FVec3 InverseMoments(const FPhysicsBodyDesc& Desc, bool Planar) noexcept
{
    if (Desc.bLockRotation || Desc.Motion != EPhysicsMotion::Dynamic) return {};
    if (Desc.Shape == EPhysicsShape::Sphere)
    {
        const float Inverse = (Planar ? 2.0f : 2.5f) / (Desc.Mass * Desc.Radius * Desc.Radius);
        return Planar ? FVec3{ 0, 0, Inverse } : FVec3{ Inverse, Inverse, Inverse };
    }
    const auto H = Desc.HalfExtent;
    const auto Around = [Mass = Desc.Mass](float A, float B)
    {
        return 3.0f / (Mass * (A * A + B * B));
    };
    if (Planar) return { 0, 0, Around(H.X, H.Y) };
    return { Around(H.Y, H.Z), Around(H.X, H.Z), Around(H.X, H.Y) };
}

FVec3 RelativeVelocity(const FBody& A, const FBody& B, const FConstraint& C) noexcept
{
    const auto& SA = A.Desc.State;
    const auto& SB = B.Desc.State;
    return SB.LinearVelocity + SB.AngularVelocity.Cross(C.LeverB)
        - SA.LinearVelocity - SA.AngularVelocity.Cross(C.LeverA);
}

float EffectiveMass(const FBody& A, const FBody& B, const FConstraint& C, FVec3 Axis) noexcept
{
    const auto TorqueA = C.LeverA.Cross(Axis);
    const auto TorqueB = C.LeverB.Cross(Axis);
    const float Denominator = A.InvMass + B.InvMass
        + TorqueA.Dot(A.InverseInertia(TorqueA)) + TorqueB.Dot(B.InverseInertia(TorqueB));
    return Denominator > 0 ? 1.0f / Denominator : 0;
}
}

FVec3 FBody::InverseInertia(FVec3 Momentum) const noexcept
{
    if (LocalInvInertia == FVec3{}) return {};
    return Axes[0] * (LocalInvInertia.X * Axes[0].Dot(Momentum))
        + Axes[1] * (LocalInvInertia.Y * Axes[1].Dot(Momentum))
        + Axes[2] * (LocalInvInertia.Z * Axes[2].Dot(Momentum));
}

void FBody::Impulse(FVec3 Value, FVec3 Lever) noexcept
{
    if (InvMass == 0) return;
    Desc.State.LinearVelocity += Value * InvMass;
    Desc.State.AngularVelocity += InverseInertia(Lever.Cross(Value));
}

FWorld::FWorld(const FPhysicsWorldDesc& Desc, std::uint64_t Id)
    : Name(Desc.Name), Settings(Desc), WorldId(Id), Planar(Desc.Dimension == ESpaceDimType::Space2D)
{
    Settings.Name = Name;
}

bool FWorld::Valid(FPhysicsBodyHandle Handle) const noexcept
{
    return Handle.World == WorldId && Handle.Index < Bodies.size() && Bodies[Handle.Index].Active
        && Bodies[Handle.Index].Generation == Handle.Generation;
}

bool FWorld::Accepts(const FPhysicsBodyDesc& Desc) const noexcept
{
    const auto& S = Desc.State;
    if (Desc.Motion > EPhysicsMotion::Dynamic || Desc.Shape > EPhysicsShape::Box || !Desc.Layer
        || !Finite(S.Position) || !Finite(S.LinearVelocity) || !Finite(S.AngularVelocity)
        || !std::isfinite(S.Rotation.LengthSq()) || S.Rotation.LengthSq() <= KMathEpsilonSq
        || !std::isfinite(Desc.GravityScale) || !std::isfinite(Desc.Friction) || Desc.Friction < 0
        || !std::isfinite(Desc.LinearDamping) || Desc.LinearDamping < 0
        || !std::isfinite(Desc.AngularDamping) || Desc.AngularDamping < 0
        || !(Desc.Restitution >= 0 && Desc.Restitution <= 1)) return false;
    if (Planar && (S.Position.Z != 0 || S.LinearVelocity.Z != 0 || S.Rotation.X != 0 || S.Rotation.Y != 0
        || S.AngularVelocity.X != 0 || S.AngularVelocity.Y != 0)) return false;
    if (Desc.Motion == EPhysicsMotion::Static && S.LinearVelocity != FVec3{}) return false;
    if ((Desc.bLockRotation || Desc.Motion == EPhysicsMotion::Static) && S.AngularVelocity != FVec3{}) return false;
    if (Desc.Motion == EPhysicsMotion::Dynamic && (!Positive(Desc.Mass) || !Positive(1.0f / Desc.Mass))) return false;
    if (Desc.Shape == EPhysicsShape::Sphere) return Positive(Desc.Radius) && Positive(Desc.Radius * Desc.Radius);
    return Finite(Desc.HalfExtent) && Positive(Desc.HalfExtent.X) && Positive(Desc.HalfExtent.Y)
        && (Planar || Positive(Desc.HalfExtent.Z));
}

FPhysicsBodyHandle FWorld::CreateBody(const FPhysicsBodyDesc& Desc) noexcept
{
    if (!Accepts(Desc)) return {};
    if (Active.size() >= KNone) return {};
    FBody Body;
    Body.ActiveIndex = static_cast<std::uint32_t>(Active.size());
    Body.Desc = Desc;
    Body.Desc.State.Rotation = Desc.State.Rotation.Normalized();
    if (Planar) Body.Desc.HalfExtent.Z = 0;
    Body.Active = true;
    if (Desc.Motion == EPhysicsMotion::Dynamic)
    {
        Body.InvMass = 1.0f / Desc.Mass;
        Body.LocalInvInertia = InverseMoments(Desc, Planar);
        if (!Desc.bLockRotation && (!Body.LocalInvInertia.IsFinite() || Body.LocalInvInertia.Z <= 0
            || (!Planar && (Body.LocalInvInertia.X <= 0 || Body.LocalInvInertia.Y <= 0)))) return {};
    }
    Body.UpdateBounds();
    try
    {
        if (FreeHead != KNone)
        {
            const auto Index = FreeHead;
            Active.push_back(Index);
            FreeHead = Bodies[Index].NextFree;
            Body.Generation = Bodies[Index].Generation;
            Bodies[Index] = Body;
        }
        else
        {
            if (Bodies.size() >= KNone) return {};
            Active.push_back(static_cast<std::uint32_t>(Bodies.size()));
            try { Bodies.push_back(Body); }
            catch (...) { Active.pop_back(); return {}; }
        }
        Contacts.clear();
        return { Active.back(), Body.Generation, WorldId };
    }
    catch (...) { return {}; }
}

bool FWorld::DestroyBody(FPhysicsBodyHandle Handle) noexcept
{
    if (!Valid(Handle)) return false;
    EndOverlaps(Handle);
    auto& Body = Bodies[Handle.Index];
    Body.Active = false;
    if (++Body.Generation != 0) // Retire exhausted slots rather than reviving old handles.
    {
        Body.NextFree = FreeHead;
        FreeHead = Handle.Index;
    }
    Active[Body.ActiveIndex] = Active.back();
    Bodies[Active.back()].ActiveIndex = Body.ActiveIndex;
    Active.pop_back();
    Contacts.clear();
    return true;
}

bool FWorld::GetBodyState(FPhysicsBodyHandle Handle, FPhysicsBodyState& Out) const noexcept
{
    if (!Valid(Handle)) return false;
    Out = Bodies[Handle.Index].Desc.State;
    return true;
}

bool FWorld::SetBodyState(FPhysicsBodyHandle Handle, const FPhysicsBodyState& State) noexcept
{
    if (!Valid(Handle)) return false;
    auto& Body = Bodies[Handle.Index];
    auto Desc = Body.Desc;
    Desc.State = State;
    if (!Accepts(Desc)) return false;
    Body.Desc.State = State;
    Body.Desc.State.Rotation = State.Rotation.Normalized();
    Body.UpdateBounds();
    Contacts.clear();
    return true;
}

bool FWorld::ApplyImpulse(FPhysicsBodyHandle Handle, const FVec3& Value) noexcept
{
    return Valid(Handle) && ApplyImpulseAtPoint(Handle, Value, Bodies[Handle.Index].Desc.State.Position);
}

bool FWorld::ApplyImpulseAtPoint(FPhysicsBodyHandle Handle, const FVec3& Value, const FVec3& Point) noexcept
{
    if (!Valid(Handle) || !Finite(Value) || !Finite(Point) || (Planar && (Value.Z != 0 || Point.Z != 0))) return false;
    auto& Body = Bodies[Handle.Index];
    if (!Body.InvMass) return false;
    const auto Saved = Body.Desc.State;
    Body.Impulse(Value, Point - Saved.Position);
    if (!Finite(Body.Desc.State.LinearVelocity) || !Finite(Body.Desc.State.AngularVelocity))
    {
        Body.Desc.State = Saved;
        return false;
    }
    Contacts.clear();
    return true;
}

bool FWorld::ShiftOrigin(const FVec3d& Delta) noexcept
{
    // Check representability in double before narrowing a rebase to float.
    const FVec3d Effective{ Delta.X, Delta.Y, Planar ? 0.0 : Delta.Z };
    if (!Delta.IsFinite() || Effective.LengthSq() > std::numeric_limits<float>::max()) return false;
    const auto Shift = [&](FVec3 P)
    {
        return FVec3{ static_cast<float>(P.X - Delta.X), static_cast<float>(P.Y - Delta.Y),
            Planar ? 0.0f : static_cast<float>(P.Z - Delta.Z) };
    };
    for (auto I : Active) if (!Finite(Shift(Bodies[I].Desc.State.Position))) return false;
    for (auto I : Active)
    {
        auto& B = Bodies[I];
        B.Desc.State.Position = Shift(B.Desc.State.Position);
        B.UpdateBounds();
    }
    Contacts.clear();
    return true;
}

bool FWorld::Integrate(float Dt) noexcept
{
    for (auto I : Active)
    {
        auto& B = Bodies[I];
        if (B.Desc.Motion == EPhysicsMotion::Static) continue;
        auto& S = B.Desc.State;
        if (B.InvMass != 0)
        {
            S.LinearVelocity += Settings.Gravity * (B.Desc.GravityScale * Dt);
            S.LinearVelocity /= 1 + B.Desc.LinearDamping * Dt;
            S.AngularVelocity /= 1 + B.Desc.AngularDamping * Dt;
        }
        S.Position += S.LinearVelocity * Dt;
        if (!Finite(S.LinearVelocity) || !Finite(S.Position) || !Finite(S.AngularVelocity)) return false;
        const float Speed = S.AngularVelocity.Length();
        if (Speed > KMathEpsilon)
            S.Rotation = (FQuat::FromAxisAngle(S.AngularVelocity, Speed * Dt) * S.Rotation).Normalized();
        B.UpdateBounds();
    }
    return true;
}

bool FWorld::Step(double Delta) noexcept
{
    if (!(Delta > 0 && Delta <= 1) || Steps == UINT64_MAX) return false;
    const float Dt = static_cast<float>(Delta / Settings.SubSteps);
    if (!(Dt > 0)) return false;
    try { Backup.resize(Bodies.size()); }
    catch (...) { return false; }
    for (auto I : Active) Backup[I] = Bodies[I].Desc.State;
    bool Success = true;
    if (Retired) (void)GetOverlaps();
    StagedCount = 0;
    try
    {
        for (std::uint32_t I = 0; I < Settings.SubSteps; ++I)
        {
            if (!Integrate(Dt)) { Success = false; break; }
            FindContacts(Samples[I % 2]);
            Constraints.resize(Pending.size());
            if (!Solve() || !StageOverlaps(I)) { Success = false; break; }
        }
        if (Success && StagedCount) Success = CommitOverlaps();
    }
    catch (...) { Success = false; }
    if (Success)
    {
        Contacts.swap(Pending);
        ++Steps;
        return true;
    }
    for (auto I : Active)
    {
        Bodies[I].Desc.State = Backup[I];
        Bodies[I].UpdateBounds();
    }
    return false;
}

bool FWorld::Solve() noexcept
{
    if (Pending.empty()) return true;
    // Cache geometry and pre-solve closing speeds once, then accumulate impulses
    // over the velocity iterations. Do not reapply restitution every iteration.
    for (std::size_t I = 0; I < Pending.size(); ++I)
    {
        const auto& Hit = Pending[I];
        if (Hit.bSensor) continue;
        const auto& A = Bodies[Hit.A.Index];
        const auto& B = Bodies[Hit.B.Index];
        auto& C = Constraints[I];
        C = {};
        C.LeverA = Hit.Point - A.Desc.State.Position;
        C.LeverB = Hit.Point - B.Desc.State.Position;
        C.Friction = std::sqrt(A.Desc.Friction) * std::sqrt(B.Desc.Friction);
        C.NormalMass = EffectiveMass(A, B, C, Hit.Normal);
        const float Speed = RelativeVelocity(A, B, C).Dot(Hit.Normal);
        if (Speed < -0.5f) C.TargetSpeed = -Speed * (std::max)(A.Desc.Restitution, B.Desc.Restitution);
    }

    for (std::uint32_t Iteration = 0; Iteration < Settings.SolverIterations; ++Iteration)
    {
        for (std::size_t I = 0; I < Pending.size(); ++I)
        {
            auto& Hit = Pending[I];
            if (Hit.bSensor) continue;
            auto& A = Bodies[Hit.A.Index];
            auto& B = Bodies[Hit.B.Index];
            auto& C = Constraints[I];
            const float Speed = RelativeVelocity(A, B, C).Dot(Hit.Normal);
            const float Total = (std::max)(0.0f, Hit.NormalImpulse + (C.TargetSpeed - Speed) * C.NormalMass);
            const FVec3 Push = Hit.Normal * (Total - Hit.NormalImpulse);
            Hit.NormalImpulse = Total;
            A.Impulse(-Push, C.LeverA);
            B.Impulse(Push, C.LeverB);

            const FVec3 Relative = RelativeVelocity(A, B, C);
            const FVec3 Tangent = Relative - Hit.Normal * Relative.Dot(Hit.Normal);
            FVec3 Trial = C.FrictionImpulse;
            const float TangentSpeed = Tangent.Length();
            if (TangentSpeed > KMathEpsilon)
                Trial -= Tangent * EffectiveMass(A, B, C, Tangent / TangentSpeed);
            const float Limit = C.Friction * Total;
            const float Length = Trial.Length();
            if (Length > Limit) Trial *= Limit / Length;
            const FVec3 Friction = Trial - C.FrictionImpulse;
            C.FrictionImpulse = Trial;
            A.Impulse(-Friction, C.LeverA);
            B.Impulse(Friction, C.LeverB);
        }
    }
    // Positional correction does not add kinetic energy.
    for (const auto& Hit : Pending)
    {
        if (Hit.bSensor) continue;
        auto& A = Bodies[Hit.A.Index];
        auto& B = Bodies[Hit.B.Index];
        const float Move = 0.8f * (std::max)(0.0f, Hit.Penetration - 0.0005f);
        const auto Offset = Hit.Normal * (Move / (A.InvMass + B.InvMass));
        A.Desc.State.Position -= Offset * A.InvMass;
        B.Desc.State.Position += Offset * B.InvMass;
    }
    for (auto I : Active)
    {
        auto& B = Bodies[I];
        if (B.InvMass == 0) continue;
        const auto& S = B.Desc.State;
        if (!Finite(S.Position) || !Finite(S.LinearVelocity) || !Finite(S.AngularVelocity)) return false;
        B.UpdateBounds();
    }
    return true;
}
}
