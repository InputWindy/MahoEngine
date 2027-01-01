// Copyright (c) 2026 Maho Engine contributors.
#include "PhysicsWorld.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Maho::PhysicsDetail
{
namespace
{
float Component(FVec3 V, int Index) noexcept
{
    return Index == 0 ? V.X : Index == 1 ? V.Y : V.Z;
}

FVec3 Abs(FVec3 V) noexcept
{
    return { std::abs(V.X), std::abs(V.Y), std::abs(V.Z) };
}

float ProjectionRadius(const FBody& B, FVec3 Axis) noexcept
{
    const auto H = B.Desc.HalfExtent;
    return H.X * std::abs(Axis.Dot(B.Axes[0])) + H.Y * std::abs(Axis.Dot(B.Axes[1]))
        + H.Z * std::abs(Axis.Dot(B.Axes[2]));
}

// Select the point of the support face nearest the common overlap center.
// This keeps a centered face-to-face collision from generating a spurious spin.
FVec3 SupportPoint(const FBody& B, FVec3 Normal, FVec3 Center, int Dimensions) noexcept
{
    FVec3 Point = B.Desc.State.Position;
    for (int I = 0; I < Dimensions; ++I)
    {
        const float Dot = Normal.Dot(B.Axes[I]);
        const float Half = Component(B.Desc.HalfExtent, I);
        const float Distance = std::abs(Dot) > 1.0e-5f ? std::copysign(Half, Dot)
            : std::clamp((Center - B.Desc.State.Position).Dot(B.Axes[I]), -Half, Half);
        Point += B.Axes[I] * Distance;
    }
    return Point;
}

bool Boxes(const FBody& A, const FBody& B, int Dimensions, FPhysicsContact& Hit) noexcept
{
    const auto Delta = B.Desc.State.Position - A.Desc.State.Position;
    Hit.Penetration = std::numeric_limits<float>::max();
    const auto TestAxis = [&](FVec3 Axis)
    {
        const float LengthSq = Axis.LengthSq();
        if (LengthSq <= 1.0e-12f) return true; // Parallel edges.
        Axis /= std::sqrt(LengthSq);
        const float Offset = Delta.Dot(Axis);
        const float Depth = ProjectionRadius(A, Axis) + ProjectionRadius(B, Axis) - std::abs(Offset);
        if (Depth < 0) return false;
        if (Depth < Hit.Penetration)
        {
            Hit.Penetration = Depth;
            Hit.Normal = Offset >= 0 ? Axis : -Axis;
        }
        return true;
    };
    for (int I = 0; I < Dimensions; ++I)
    {
        if (!TestAxis(A.Axes[I]) || !TestAxis(B.Axes[I])) return false;
    }
    if (Dimensions == 3)
    {
        for (const auto& X : A.Axes)
            for (const auto& Y : B.Axes)
                if (!TestAxis(X.Cross(Y))) return false;
    }
    const auto OverlapMid = [&](int I)
    {
        return 0.5f * ((std::max)(Component(A.Bounds.Min, I), Component(B.Bounds.Min, I))
            + (std::min)(Component(A.Bounds.Max, I), Component(B.Bounds.Max, I)));
    };
    const FVec3 Mid{ OverlapMid(0), OverlapMid(1), OverlapMid(2) };
    Hit.Point = (SupportPoint(A, Hit.Normal, Mid, Dimensions)
        + SupportPoint(B, -Hit.Normal, Mid, Dimensions)) * 0.5f;
    return true;
}

bool SphereBox(const FBody& Sphere, const FBody& Box, int Dimensions, FPhysicsContact& Hit) noexcept
{
    const auto Delta = Sphere.Desc.State.Position - Box.Desc.State.Position;
    FVec3 Closest = Box.Desc.State.Position;
    float Nearest = std::numeric_limits<float>::max();
    FVec3 Outward{};
    for (int I = 0; I < Dimensions; ++I)
    {
        const float D = Box.Axes[I].Dot(Delta);
        const float Half = Component(Box.Desc.HalfExtent, I);
        Closest += Box.Axes[I] * std::clamp(D, -Half, Half);
        const float Depth = Half - std::abs(D);
        if (Depth < Nearest)
        {
            Nearest = Depth;
            Outward = D >= 0 ? Box.Axes[I] : -Box.Axes[I];
        }
    }
    if (Nearest >= 0)
    {
        Hit.Normal = -Outward;
        Hit.Point = Sphere.Desc.State.Position + Outward * Nearest;
        Hit.Penetration = Sphere.Desc.Radius + Nearest;
        return true;
    }
    const auto TowardBox = Closest - Sphere.Desc.State.Position;
    const float Distance = TowardBox.Length();
    if (Distance > Sphere.Desc.Radius) return false;
    Hit.Normal = Distance > 0 ? TowardBox / Distance : -Outward;
    Hit.Point = Closest;
    Hit.Penetration = Sphere.Desc.Radius - Distance;
    return true;
}

bool Intersect(const FBody& A, const FBody& B, int Dimensions, FPhysicsContact& Hit) noexcept
{
    if (A.Desc.Shape == EPhysicsShape::Box)
    {
        if (B.Desc.Shape == EPhysicsShape::Box) return Boxes(A, B, Dimensions, Hit);
        if (!SphereBox(B, A, Dimensions, Hit)) return false;
        Hit.Normal = -Hit.Normal;
        return true;
    }
    if (B.Desc.Shape == EPhysicsShape::Box) return SphereBox(A, B, Dimensions, Hit);
    const auto Offset = B.Desc.State.Position - A.Desc.State.Position;
    const float Radius = A.Desc.Radius + B.Desc.Radius;
    const float Distance = Offset.Length();
    if (Distance > Radius) return false;
    Hit.Normal = Distance > 0 ? Offset / Distance : FVec3{ 1, 0, 0 };
    Hit.Penetration = Radius - Distance;
    Hit.Point = A.Desc.State.Position + Hit.Normal * (A.Desc.Radius - 0.5f * Hit.Penetration);
    return true;
}

// Project the original direction before converting to metres. Rounding a
// normalized direction first can move an exact hit past either closed bound.
struct FQueryRay
{
    FVec3d Origin, Direction, Unit;
    double Length, LengthSq, TMin;
};

bool RayShape(const FBody& B, int Dimensions, const FQueryRay& Ray, double& Distance, FVec3& Normal) noexcept
{
    const auto FromCenter = Ray.Origin - FVec3d::FromFloat(B.Desc.State.Position);
    if (B.Desc.Shape == EPhysicsShape::Sphere)
    {
        // |offset x direction| is the perpendicular distance scaled by
        // |direction|. Reject misses before dividing or taking a square root.
        const double Radius = B.Desc.Radius;
        const auto Cross = FromCenter.Cross(Ray.Direction);
        const double Radicand = Radius * Radius * Ray.LengthSq - Cross.LengthSq();
        if (!(Radicand >= 0)) return false;
        const double Along = -FromCenter.Dot(Ray.Direction) / Ray.Length;
        const double Half = std::sqrt(Radicand) / Ray.Length;
        if (Along + Half < Ray.TMin || Along - Half > Distance) return false;
        const double Entry = Along - Half;
        Distance = (std::max)(Ray.TMin, Entry);
        if (Entry >= Ray.TMin)
        {
            const auto Perp = Ray.Direction.Cross(Cross) / Ray.LengthSq;
            Normal = ((Perp - Ray.Unit * Half) / Radius).ToFloat();
        }
        return true;
    }

    double Entry = Ray.TMin;
    double Exit = Distance;
    for (int I = 0; I < Dimensions; ++I)
    {
        const auto Axis = FVec3d::FromFloat(B.Axes[I]);
        const double Origin = FromCenter.Dot(Axis);
        const double Direction = Ray.Direction.Dot(Axis);
        const double Extent = Component(B.Desc.HalfExtent, I);
        if (Direction == 0)
        {
            if (std::abs(Origin) > Extent) return false;
            continue;
        }
        double Near = (-Extent - Origin) * Ray.Length / Direction;
        double Far = (Extent - Origin) * Ray.Length / Direction;
        if (Near > Far) std::swap(Near, Far);
        if (Near >= Entry)
        {
            Entry = Near;
            Normal = Direction < 0 ? B.Axes[I] : -B.Axes[I];
        }
        Exit = (std::min)(Exit, Far);
        if (Entry > Exit) return false;
    }
    Distance = Entry;
    return true;
}
}

void FBody::UpdateBounds() noexcept
{
    const auto Q = Desc.State.Rotation;
    Axes = { Q.RotateVector(FVec3{ 1, 0, 0 }), Q.RotateVector(FVec3{ 0, 1, 0 }), Q.RotateVector(FVec3{ 0, 0, 1 }) };
    const auto H = Desc.HalfExtent;
    const auto E = Desc.Shape == EPhysicsShape::Box
        ? Abs(Axes[0]) * H.X + Abs(Axes[1]) * H.Y + Abs(Axes[2]) * H.Z
        : FVec3{ Desc.Radius, Desc.Radius, Desc.Radius };
    Bounds = FAabb3::FromCenterExtent(Desc.State.Position, E);
}

void FWorld::FindContacts(FPairs& Sample)
{
    Sample.clear();
    Pending.clear();
    if (Active.size() < 2) return;

    // Sweep along the widest center span. A stable slot tie break keeps results
    // independent of the order in which the preceding sweep visited equal keys.
    FAabb3 Centers;
    for (auto I : Active) Centers.Encapsulate(Bodies[I].Desc.State.Position);
    const auto Size = Centers.Max - Centers.Min;
    int Axis = Size.Y > Size.X ? 1 : 0;
    if (!Planar && Size.Z > Component(Size, Axis)) Axis = 2;
    const auto Start = [&](std::uint32_t I) { return Component(Bodies[I].Bounds.Min, Axis); };
    std::sort(Active.begin(), Active.end(), [&](auto A, auto B)
    {
        return Start(A) < Start(B) || (Start(A) == Start(B) && A < B);
    });

    // Repair reverse indices before the first potentially throwing contact append.
    for (std::size_t I = 0; I < Active.size(); ++I)
        Bodies[Active[I]].ActiveIndex = static_cast<std::uint32_t>(I);

    for (std::size_t I = 0; I < Active.size(); ++I)
    {
        const auto& A = Bodies[Active[I]];
        const float End = Component(A.Bounds.Max, Axis);
        for (auto J = I + 1; J < Active.size() && Start(Active[J]) <= End; ++J)
        {
            const auto& B = Bodies[Active[J]];
            const bool Sensor = A.Desc.bSensor || B.Desc.bSensor;
            if ((!Sensor && !A.InvMass && !B.InvMass) || !(A.Desc.Layer & B.Desc.CollidesWith)
                || !(B.Desc.Layer & A.Desc.CollidesWith) || !A.Bounds.Intersects(B.Bounds)) continue;
            FPhysicsContact Hit{};
            if (!Intersect(A, B, Planar ? 2 : 3, Hit)) continue;
            Hit.A = { Active[I], A.Generation, WorldId };
            Hit.B = { Active[J], B.Generation, WorldId };
            Hit.bSensor = Sensor;
            Pending.push_back(Hit);
            if (Sensor)
            {
                FPhysicsOverlapPair Pair{
                    {Hit.A, A.Desc.UserData, A.Desc.UserTag, A.Desc.bSensor},
                    {Hit.B, B.Desc.UserData, B.Desc.UserTag, B.Desc.bSensor}};
                if (Hit.A.Index > Hit.B.Index) std::swap(Pair.A, Pair.B);
                Sample.push_back(Pair);
            }
        }
    }
}

bool FWorld::Raycast(const FRay3& Ray, FPhysicsRaycastHit& Out, std::uint64_t Mask) const noexcept
{
    const auto Direction = FVec3d::FromFloat(Ray.Direction);
    const double LengthSq = Direction.LengthSq();
    const double Length = std::sqrt(LengthSq);
    if (!Mask || !Ray.Origin.IsFinite() || !(Length > 0) || !std::isfinite(Length)
        || !(Ray.TMin >= 0 && Ray.TMin <= Ray.TMax) || !std::isfinite(Ray.TMax)
        || (Planar && (Ray.Origin.Z != 0 || Ray.Direction.Z != 0))) return false;
    const FQueryRay Query{FVec3d::FromFloat(Ray.Origin), Direction, Direction / Length, Length, LengthSq, Ray.TMin};
    const auto InsideNormal = -Query.Unit.ToFloat();
    FPhysicsRaycastHit Best;
    double Closest = Ray.TMax;
    for (auto I : Active)
    {
        const auto& B = Bodies[I];
        if (!(B.Desc.Layer & Mask)) continue;
        auto Normal = InsideNormal;
        double Distance = Closest;
        if (!RayShape(B, Planar ? 2 : 3, Query, Distance, Normal)) continue;
        if (Best.Body.IsValid() && Distance == Closest && I > Best.Body.Index) continue;
        Closest = Distance;
        Best.Body = { I, B.Generation, WorldId };
        Best.UserData = B.Desc.UserData;
        Best.Normal = Normal;
    }
    if (!Best.Body.IsValid()) return false;
    Best.Distance = static_cast<float>(Closest);
    Best.Point = (Query.Origin + Query.Unit * Closest).ToFloat();
    Out = Best;
    return true;
}
}
