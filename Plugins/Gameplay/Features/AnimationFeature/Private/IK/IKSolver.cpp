// Copyright (c) 2026 Maho Engine contributors.
#include <IK/IK.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace Maho
{
namespace
{
FVec3d Position(const FMat4& M) noexcept { return {M.M[12], M.M[13], M.M[14]}; }

FVec3d UnitOr(FVec3d V, FVec3d Fallback) noexcept
{
    const double Size = V.Length();
    return Size > KMathEpsilonDouble ? V / Size : Fallback;
}

FVec3d Perpendicular(FVec3d Direction, bool Planar) noexcept
{
    if (Planar || std::abs(Direction.Z) < .8)
        return FVec3d{-Direction.Y, Direction.X, 0}.Normalized();
    return FVec3d{0, -Direction.Z, Direction.Y}.Normalized();
}

// Rotate one unit vector onto another. For the antipodal case, pick a
// reproducible axis. In planar worlds the only allowed rotation axis is Z.
FQuat Align(FVec3 From, FVec3 To, bool Planar) noexcept
{
    const auto Cross = From.Cross(To);
    const auto Sin = Cross.Length();
    const auto Cos = From.Dot(To);
    if (Sin > KMathEpsilon) return FQuat::FromAxisAngle(Cross / Sin, std::atan2(Sin, Cos));
    if (Cos >= 0) return FQuat::Identity();
    const auto Axis = Planar ? FVec3{0, 0, 1} : Perpendicular(FVec3d::FromFloat(From), false).ToFloat();
    return {Axis.X, Axis.Y, Axis.Z, 0};
}

struct FLink
{
    std::size_t Parent;
    std::size_t Child;
    double Length;
    FVec3d Original;
    double MinReach;
    double MaxReach;
};

class FIKSolver final : public IIKSolver
{
public:
    bool Solve(const FIKInput& In, std::span<FAnimBonePose> Local,
        std::span<FMat4> Model, FIKResult& Result) noexcept override
    {
        const auto N = In.Local.size();
        const auto& G = In.Goal;
        if (N > INT32_MAX || In.Parents.size() != N || Local.size() < N || Model.size() < N
            || G.Root >= G.Tip || G.Tip >= N || G.Method > EIKMethod::Chain
            || !G.Target.IsFinite() || !G.Pole.IsFinite() || !(G.Weight >= 0 && G.Weight <= 1)
            || In.Dimension > ESpaceDimType::Space3D) return false;
        try
        {
            Pose.assign(In.Local.begin(), In.Local.end());
            Matrices.resize(N);
            Planar = In.Dimension != ESpaceDimType::Space3D;
            if (!Compose(In) || !BuildChain(In)) return false;
            FIKResult Next{};
            if (G.Weight > 0)
            {
                Next.Status = Resolve(In);
                if (!Compose(In)) return false;
            }
            const auto Error = (Position(Matrices[G.Tip]) - FVec3d::FromFloat(G.Target)).Length();
            if (!(Error <= (std::numeric_limits<float>::max)())) return false;
            Next.Error = static_cast<float>(Error);
            std::ranges::copy(Pose, Local.begin());
            std::ranges::copy(Matrices, Model.begin());
            Result = Next;
            return true;
        }
        catch (...) { return false; }
    }

private:
    bool Compose(const FIKInput& In) noexcept
    {
        for (std::size_t I = 0; I < Pose.size(); ++I)
        {
            const auto Parent = In.Parents[I];
            const auto& B = Pose[I];
            const auto Norm = B.Rotation.LengthSq();
            if (Parent < -1 || Parent >= static_cast<std::int32_t>(I)
                || !std::isfinite(Norm) || Norm <= KMathEpsilonSq || !B.Position.IsFinite()
                || !B.Scale.IsFinite() || (Planar && (B.Rotation.X != 0 || B.Rotation.Y != 0))
                || (In.Dimension == ESpaceDimType::Space2D && (B.Position.Z != 0 || B.Scale.Z != 1)))
                return false;
            const auto M = FMat4::MakeTRS(B.Position, B.Rotation.Normalized(), B.Scale);
            Matrices[I] = Parent < 0 ? M : Matrices[static_cast<std::size_t>(Parent)] * M;
            for (float V : Matrices[I].M) if (!std::isfinite(V)) return false;
        }
        return true;
    }

    bool BuildChain(const FIKInput& In)
    {
        Links.clear();
        const auto& G = In.Goal;
        double Sum = 0, Longest = 0;
        // Store the exact radius interval of each suffix. Parents precede
        // children, so invalid ancestry fails without walking a cycle.
        for (std::size_t I = G.Tip; I != G.Root;)
        {
            if (In.Parents[I] < static_cast<std::int32_t>(G.Root)) return false;
            const auto P = static_cast<std::size_t>(In.Parents[I]);
            const auto V = Position(Matrices[I]) - Position(Matrices[P]);
            const auto Length = V.Length();
            if (Length <= KMathEpsilon || (Planar && Pose[I].Position.Z != 0)
                || Pose[I].Position.Normalized() == FVec3{}) return false;
            Sum += Length;
            Longest = (std::max)(Length, Longest);
            Links.push_back({P, I, Length, V / Length, (std::max)(0., 2 * Longest - Sum), Sum});
            I = P;
        }
        if (G.Method == EIKMethod::TwoBone && Links.size() != 2) return false;
        if (Planar && Position(Matrices[G.Root]).Z != G.Target.Z) return false;
        std::reverse(Links.begin(), Links.end());
        RootParent = FQuat::Identity();
        for (auto I = In.Parents[G.Tip]; I >= 0; I = In.Parents[I])
        {
            const auto& B = Pose[I];
            const auto S = B.Scale;
            if (S.X <= 0 || S.X != S.Y || (!Planar && S.X != S.Z)) return false;
            if (I < static_cast<std::int32_t>(G.Root))
                RootParent = (B.Rotation.Normalized() * RootParent).Normalized();
        }
        return true;
    }

    EIKStatus Resolve(const FIKInput& In) noexcept
    {
        const auto& G = In.Goal;
        auto Current = Position(Matrices[G.Root]);
        auto Pole = FVec3d::FromFloat(G.Pole);
        if (Planar) Pole.Z = Current.Z;
        const auto V = FVec3d::FromFloat(G.Target) - Current;
        const double Distance = V.Length();
        const auto& First = Links.front();
        const auto Reach = std::clamp(Distance, First.MinReach, First.MaxReach);
        const auto OldAim = Position(Matrices[G.Tip]) - Current;
        // An unconstrained chain already on target should preserve its bend.
        // TwoBone still reacts to a pole edit without any target movement.
        if (G.Method == EIKMethod::Chain && OldAim == V)
            return G.Weight < 1 ? EIKStatus::Weighted : EIKStatus::Reached;
        const auto Target = Current + UnitOr(V, UnitOr(OldAim, First.Original)) * Reach;
        auto Parent = RootParent;
        for (std::size_t I = 0; I < Links.size(); ++I)
        {
            const auto& L = Links[I];
            const auto Delta = Target - Current;
            const double D = Delta.Length();
            const auto Axis = UnitOr(Delta, L.Original);
            auto Direction = Axis;
            if (I + 1 < Links.size())
            {
                if (D <= KMathEpsilonDouble) Direction = UnitOr(Pole - Current, L.Original);
                else
                {
                    // Intersect the remaining reach with the interval allowed
                    // by the current triangle. One remaining link fixes R.
                    const auto& Next = Links[I + 1];
                    const double Low = (std::max)(Next.MinReach, std::abs(D - L.Length));
                    const double High = (std::max)(Low, (std::min)(Next.MaxReach, D + L.Length));
                    const auto Bend = Axis.Cross(L.Original).Cross(Axis);
                    const bool FollowPose = G.Method == EIKMethod::Chain && Bend.LengthSq() > KMathEpsilonSq;
                    const double R = FollowPose
                        ? std::clamp((Delta - L.Original * L.Length).Length(), Low, High)
                        : (Low + High) * .5;
                    const double Cos = std::clamp((D * D + L.Length * L.Length - R * R)
                        / (2 * D * L.Length), -1., 1.);
                    const auto Preferred = Axis.Cross(Pole - Current).Cross(Axis);
                    const auto Side = FollowPose ? Bend.Normalized()
                        : UnitOr(Preferred, UnitOr(Bend, Perpendicular(Axis, Planar)));
                    Direction = Axis * Cos + Side * std::sqrt((std::max)(0., 1 - Cos * Cos));
                }
            }
            const auto Base = Pose[L.Parent].Rotation.Normalized();
            const auto From = Base.RotateVector(Pose[L.Child].Position.Normalized());
            const auto To = Parent.Conjugate().RotateVector(Direction.ToFloat());
            const auto Full = (Align(From, To, Planar) * Base).Normalized();
            Pose[L.Parent].Rotation = G.Weight == 1 ? Full : FQuat::Slerp(Base, Full, G.Weight);
            Parent = (Parent * Full).Normalized();
            Current += Direction * L.Length;
        }
        if (G.Weight < 1) return EIKStatus::Weighted;
        return Distance == Reach ? EIKStatus::Reached : EIKStatus::Clamped;
    }

    bool Planar = false;
    FQuat RootParent{};
    std::vector<FLink> Links;
    std::vector<FAnimBonePose> Pose;
    std::vector<FMat4> Matrices;
};
} // namespace

std::unique_ptr<IIKSolver> CreateIKSolver() { return std::make_unique<FIKSolver>(); }
} // namespace Maho
