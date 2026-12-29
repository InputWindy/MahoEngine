// Copyright (c) 2026 Maho Engine contributors.
#include <AIFeature/AIPerceptionFeature.h>
#include <GameplayFramework/ComponentObservation.h>
#include <SceneComponent/SceneComponents.h>

#include <cmath>
#include <utility>

namespace Maho
{
namespace
{
using FSensor = FAIPerceptionSensorComponent;
using FTarget = FAIPerceptionTargetComponent;

struct FCandidate
{
    FEntity Entity;
    FEntityGuid Guid;
    FTarget Bits;
    FVec3d Position;
};

struct FResult
{
    FEntity Observer;
    FEntity Target{};
    FEntityGuid Guid{};
    double DistanceSquared = 0;
    std::uint64_t Facts = 0;
};

template <ESpaceDimType Dim>
FVec3d Forward(const TWorldTransformComponent<Dim>& World) noexcept
{
    if constexpr (Dim == ESpaceDimType::Space3D)
    {
        const auto& Q = World.Absolute.Rotation;
        if (!std::isfinite(Q.LengthSq()) || Q.LengthSq() <= KMathEpsilonSq) { return {}; }
        return Q.Normalized().RotateVector(FVec3d{1, 0, 0}).Normalized();
    }
    else
    {
        double Angle;
        if constexpr (Dim == ESpaceDimType::Space2D) { Angle = World.Absolute.RotationRad; }
        else { Angle = World.Absolute.YawRad; }
        return {std::cos(Angle), std::sin(Angle), 0};
    }
}
} // namespace

struct FAIPerceptionFeature::FState
{
    IECSRegistry& Registry;
    FAIPerceptionSources Sources;
    FAIPerceptionStats Stats;
    FComponentObservation Observation;
    std::vector<FCandidate> Targets;
    std::vector<std::uint64_t> Candidates;
    std::vector<FResult> Results;
    std::vector<FEntity> Tracked;

    explicit FState(IECSRegistry& R) : Registry(R) {}

    void Publish(const FResult& Result) noexcept
    {
        const auto E = Result.Observer;
        const auto* Sensor = Registry.GetComponentConst<FSensor>(E);
        if (Sensor && (Sensor->Target != Result.Target || Sensor->TargetGuid != Result.Guid
                       || Sensor->DistanceSquared != Result.DistanceSquared))
        {
            auto* Out = Registry.GetComponent<FSensor>(E);
            Out->Target = Result.Target;
            Out->TargetGuid = Result.Guid;
            Out->DistanceSquared = Result.DistanceSquared;
        }
        const auto* Agent = Registry.GetComponentConst<FAIAgentComponent>(E);
        if (Agent && Agent->PerceptionFacts != Result.Facts)
        {
            Registry.GetComponent<FAIAgentComponent>(E)->PerceptionFacts = Result.Facts;
            ++Stats.FactWrites;
        }
    }

    template <ESpaceDimType Dim>
    bool Sense(FResult& Best, const FSensor& Sensor, const TWorldTransformComponent<Dim>& World,
               const FVec3d& CurrentOrigin)
    {
        using FSpace = TSpaceTraits<Dim>;
        const auto Origin = FSpace::GetAbsolutePosition3d(World.Absolute);
        if (!Origin.IsFinite() || !std::isfinite(Sensor.Range) || Sensor.Range <= 0
            || !(Sensor.CosHalfAngle >= -1 && Sensor.CosHalfAngle <= 1)
            || !Sensor.LayerMask || !Sensor.FactionMask) { return true; }
        const bool Directional = Sensor.CosHalfAngle > -1;
        const auto Axis = Directional ? Forward(World) : FVec3d{};
        if (Directional && !(Axis.LengthSq() > 0)) { return true; }
        const double Limit = static_cast<double>(Sensor.Range) * Sensor.Range;
        auto Consider = [&](const FCandidate& C)
        {
            if (C.Entity == Best.Observer || !C.Guid.IsValid()
                || !(C.Bits.FactionBits & Sensor.FactionMask) || !(C.Bits.LayerBits & Sensor.LayerMask)) { return; }
            const auto Offset = C.Position - Origin;
            const auto Distance = Offset.LengthSq();
            if (!(Distance <= Limit) || (Best.Target.IsValid() && (Distance > Best.DistanceSquared
                || (Distance == Best.DistanceSquared && !(C.Guid < Best.Guid))))) { return; }
            if (Directional && Axis.Dot(Offset) < Sensor.CosHalfAngle * std::sqrt(Distance)) { return; }
            if (Sources.Visible)
            {
                ++Stats.VisibilityChecks;
                if (!Sources.Visible(Best.Observer, C.Entity)) { return; }
            }
            Best.Target = C.Entity;
            Best.Guid = C.Guid;
            Best.DistanceSquared = Distance;
            Best.Facts = Sensor.TargetFacts;
        };
        if (!Sources.Query)
        {
            Stats.Candidates += Targets.size();
            for (const auto& Target : Targets) { Consider(Target); }
            return true;
        }

        Candidates.clear();
        // OnOriginShift has already moved the index. Scene publishes its new relative
        // rows later this tick, so recompute the center from the absolute pose.
        auto Center = (Origin - CurrentOrigin).ToFloat();
        if constexpr (Dim == ESpaceDimType::Space2D) { Center.Z = 0; }
        if (!Center.IsFinite()) { return true; }
        if (!Sources.Query(Best.Observer, Center, Sensor.Range, Candidates)) { return false; }
        Stats.Candidates += Candidates.size();
        for (const auto Packed : Candidates)
        {
            const auto E = FEntity::Unpack(Packed);
            // A published index may still refer to an entity removed or deactivated this tick.
            const auto* Bits = Registry.GetComponentConst<FTarget>(E);
            if (!Bits || !Registry.IsPartitionGroupActive(Registry.GetEntityPartitionGroup(E))) { continue; }
            const auto* Identity = Registry.GetComponentConst<FEntityGuidComponent>(E);
            const auto* Pose = Registry.GetComponentConst<TWorldTransformComponent<Dim>>(E);
            if (Identity && Pose) { Consider({E, Identity->Guid, *Bits, FSpace::GetAbsolutePosition3d(Pose->Absolute)}); }
        }
        return true;
    }

    template <ESpaceDimType Dim>
    bool Tick(const FGameplayTickContext& Context)
    {
        using FWorld = TWorldTransformComponent<Dim>;
        const auto& R = std::as_const(Registry);
        Stats = {};
        if (!Context.Synchronize<FAIAgentComponent, FSensor, FTarget, FEntityGuidComponent, FWorld>()) { return false; }
        if (!Sources.Query && !Sources.Visible
            && !Observation.Changed<FAIAgentComponent, FSensor, FTarget, FEntityGuidComponent, FWorld>(R)) { return true; }

        // Freeze value rows once for small worlds. A spatial source bypasses this scan entirely.
        Targets.clear();
        if (!Sources.Query)
        {
            R.Query().ForEach([&](FEntity E, const FTarget& Bits, const FEntityGuidComponent& Id, const FWorld& W)
            {
                Targets.push_back({E, Id.Guid, Bits, TSpaceTraits<Dim>::GetAbsolutePosition3d(W.Absolute)});
            });
        }
        Results.clear();
        bool Ok = true;
        R.Query().ForEach([&](FEntity E, const FSensor& Sensor)
        {
            if (!Ok) { return; }
            auto& Result = Results.emplace_back(FResult{E});
            if (!R.HasComponent<FAIAgentComponent>(E)) { return; }
            const auto* Pose = R.GetComponentConst<FWorld>(E);
            if (!Pose) { return; }
            ++Stats.Sensors;
            Ok = Sense(Result, Sensor, *Pose, Context.Origin);
            if (Result.Target.IsValid()) { ++Stats.Hits; }
        });
        if (!Ok) { return false; }

        // Complete queries and allocations before publishing any result. A removed sensor
        // may leave its agent alive. Track full handles so a recycled index cannot inherit it.
        if (Stats.Hits > Tracked.capacity()) { Tracked.reserve(Results.capacity()); }
        for (const auto E : Tracked)
        {
            if (!R.HasComponent<FSensor>(E) || !R.IsPartitionGroupActive(R.GetEntityPartitionGroup(E))) { Publish({E}); }
        }
        Tracked.clear();
        for (const auto& Result : Results)
        {
            Publish(Result);
            if (Result.Target.IsValid()) { Tracked.push_back(Result.Observer); }
        }
        Observation.Commit(R);
        return true;
    }
};

FAIPerceptionFeature::FAIPerceptionFeature() = default;
FAIPerceptionFeature::~FAIPerceptionFeature() = default;

bool FAIPerceptionFeature::OnAttach(const FGameplayContext& Context)
{
    if (State || !Context.Registry) { return false; }
    auto& R = *Context.Registry;
    try
    {
        if (!R.RegisterComponent<FAIAgentComponent>() || !R.RegisterComponent<FSensor>()
            || !R.RegisterComponent<FTarget>() || !R.RegisterComponent<FEntityGuidComponent>()) { return false; }
        switch (Context.Dimension)
        {
        case ESpaceDimType::Space2D: if (!R.RegisterComponent<FWorldTransform2DComponent>()) { return false; } break;
        case ESpaceDimType::Space2_5D: if (!R.RegisterComponent<FWorldTransform2_5DComponent>()) { return false; } break;
        case ESpaceDimType::Space3D: if (!R.RegisterComponent<FWorldTransform3DComponent>()) { return false; } break;
        default: return false;
        }
        State = std::make_unique<FState>(R);
        return true;
    }
    catch (...) { return false; }
}

void FAIPerceptionFeature::OnDetach(const FGameplayContext& Context) noexcept
{
    if (!State || &State->Registry != Context.Registry) { return; }
    for (const auto E : State->Tracked) { State->Publish({E}); }
    State.reset();
}

bool FAIPerceptionFeature::SetSources(FAIPerceptionSources Sources) noexcept
{
    if (!State) { return false; }
    State->Sources = std::move(Sources);
    State->Observation = {};
    return true;
}

bool FAIPerceptionFeature::SupportsReplay() const noexcept
{
    return !State || (!State->Sources.Query && !State->Sources.Visible);
}

FAIPerceptionStats FAIPerceptionFeature::GetLastStats() const noexcept
{
    return State ? State->Stats : FAIPerceptionStats{};
}

void FAIPerceptionFeature::OnTick(const FGameplayTickContext& Context)
{
    if (!State || Context.Registry != &State->Registry) { Context.Fail(); return; }
    try
    {
        switch (Context.Dimension)
        {
        case ESpaceDimType::Space2D: if (State->Tick<ESpaceDimType::Space2D>(Context)) { return; } break;
        case ESpaceDimType::Space2_5D: if (State->Tick<ESpaceDimType::Space2_5D>(Context)) { return; } break;
        case ESpaceDimType::Space3D: if (State->Tick<ESpaceDimType::Space3D>(Context)) { return; } break;
        default: break;
        }
    }
    catch (...) {}
    State->Stats = {};
    Context.Fail();
}
} // namespace Maho
