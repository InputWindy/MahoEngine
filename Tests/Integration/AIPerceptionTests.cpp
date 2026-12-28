// Copyright (c) 2026 Maho Engine contributors.
#include <AIFeature/AIPerceptionFeature.h>
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/EngineBase.h>
#include <SceneComponent/SceneComponents.h>
#if !defined(MAHO_TEST_PERCEPTION_ECS_ONLY)
#include <AIFeature/AIFeature.h>
#include <SceneFeature/SceneFeature.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace
{
using namespace Maho;
using FSensor = FAIPerceptionSensorComponent;
using FTarget = FAIPerceptionTargetComponent;
using FAgent = FAIAgentComponent;
using EResult = EGameplayTickResult;
#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "AIPerception line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

constexpr auto D2 = ESpaceDimType::Space2D;
constexpr auto D25 = ESpaceDimType::Space2_5D;
constexpr auto D3 = ESpaceDimType::Space3D;
constexpr FAssetGuid Behavior{1, 3};
constexpr std::uint64_t Seen = std::uint64_t{1} << 63, Project = 2, Shared = 8;

template <ESpaceDimType Dim>
TWorldTransformComponent<Dim> Pose(double X, double Y = 0, double Z = 0)
{
    TWorldTransformComponent<Dim> W{};
    if constexpr (Dim == D2) { W.Absolute.Position = {X, Y}; }
    else if constexpr (Dim == D25)
    {
        W.Absolute.PlanarPosition = {X, Y};
        W.Absolute.Elevation = Z;
    }
    else { W.Absolute.Position = {X, Y, Z}; }
    return W;
}

#if !defined(MAHO_TEST_PERCEPTION_ECS_ONLY)
bool Register(FAIFeature& AI)
{
    const FAITransition Wake[]{{1, Seen | Project, 0}};
    const FAITransition Sleep[]{{0, 0, Seen}, {0, 0, Project}};
    const FAIStateDesc States[]{{10, Wake}, {20, Sleep}};
    return AI.RegisterProgram(Behavior, States);
}

template <ESpaceDimType Dim>
bool Exercise()
{
    using FWorld = TWorldTransformComponent<Dim>;
    FAIPerceptionFeature Perception;
    TGameplayFramework<Dim> Game;
    auto* AI = Game.template AddFeature<FAIFeature>(FAIWorldDesc{.ThinkBudgetMs = 0});
    CHECK(AI && !Perception.SetSources({}) && Game.AttachExternalFeature(&Perception));
    CHECK(Game.Initialize() && Register(*AI) && Perception.SupportsReplay());
    CHECK(!Game.template AddFeature<FAIPerceptionFeature>());
    IECSRegistry& R = Game.GetRegistry();
    constexpr FSensor Sensor{5, 0.75f, 4, 8, Seen | Shared};
    const auto Eye = R.CreateEntityInPartition(3, FAgent{Behavior, Project | Shared}, Sensor, Pose<Dim>(0),
        FTarget{4, 8}, FEntityGuidComponent{{1, 1}});
    const auto Add = [&](std::uint64_t Id, FWorld W, FTarget T = {4, 8})
    {
        return R.CreateEntityInPartition(7, FEntityGuidComponent{{0, Id}}, W, T);
    };
    // A nearer self, invalid GUID, wrong faction, wrong layer, out of cone and out of range.
    CHECK(Eye.IsValid() && Add(0, Pose<Dim>(1)).IsValid());
    CHECK(Add(2, Pose<Dim>(1), {2, 8}).IsValid() && Add(3, Pose<Dim>(1), {4, 16}).IsValid());
    const auto Behind = Add(4, Pose<Dim>(-1));
    CHECK(Behind.IsValid() && Add(5, Pose<Dim>(5.01)).IsValid());
    if constexpr (Dim != D2)
    {
        CHECK(Add(6, Pose<Dim>(2, 0, 5)).IsValid() && Add(7, Pose<Dim>(1, 0, 2)).IsValid());
    }
    const auto Later = Add(10, Pose<Dim>(4, 3));
    const auto Earlier = Add(9, Pose<Dim>(4, -3));
    CHECK(Later.IsValid() && Earlier.IsValid());
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.125;
    const auto Step = [&] { ++Frame.FrameNumber; return Game.Tick(Frame) == EResult::Success; };
    const auto Read = [&]() -> const auto& { return *R.GetComponentConst<FSensor>(Eye); };
    const auto Agent = [&]() -> const auto& { return *R.GetComponentConst<FAgent>(Eye); };
    FAIDecision Decision{};
    CHECK(Step() && Read().Target == Earlier && Read().TargetGuid.Low == 9 && Read().DistanceSquared == 25);
    CHECK(Agent().Facts == (Project | Shared) && Agent().EffectiveFacts() == (Seen | Project | Shared));
    CHECK(AI->GetDecision(Eye, Decision) && Decision.HasConsumedFacts() && Decision.Action == 20);
    CHECK(Step() && Step() && !Perception.GetLastStats().Sensors && !AI->GetLastSyncStats().Evaluated);

    auto* W = R.GetComponent<FWorld>(Eye);
    if constexpr (Dim == D2) { W->Absolute.RotationRad = 3.14159265f; }
    else if constexpr (Dim == D25) { W->Absolute.YawRad = 3.14159265f; }
    else { W->Absolute.Rotation = FQuat::FromAxisAngle({0, 1, 0}, 3.14159265f); }
    CHECK(Step() && Read().Target == Behind && !Perception.GetLastStats().FactWrites);
    *R.GetComponent<FWorld>(Eye) = Pose<Dim>(0);
    R.GetComponent<FSensor>(Eye)->Range = std::numeric_limits<float>::quiet_NaN();
    CHECK(Step() && !Read().Target.IsValid() && !Read().TargetGuid.IsValid() && Read().DistanceSquared == 0);
    CHECK(Agent().Action == 10 && Agent().EffectiveFacts() == (Project | Shared));
    R.GetComponent<FSensor>(Eye)->Range = 5;

    std::vector<std::uint64_t> Frozen{Later.Pack(), Earlier.Pack(), Earlier.Pack(), 0, Eye.Pack()};
    bool Occlude = false;
    FAIPerceptionSources Sources;
    Sources.Query = [&](FEntity E, const FVec3& Center, float Radius, auto& Out)
    {
        if (!Out.empty() || E != Eye || Radius != 5 || Center.X != 0) { return false; }
        Out = Frozen;
        return true;
    };
    Sources.Visible = [&](FEntity E, FEntity T) { return E == Eye && !(Occlude && T == Earlier); };
    CHECK(Perception.SetSources(Sources) && !Perception.SupportsReplay() && Step() && Read().Target == Earlier);
    std::reverse(Frozen.begin(), Frozen.end());
    CHECK(Step() && Read().Target == Earlier && AI->GetDecision(Eye, Decision));
    const auto Last = Decision.FactsRevision;
    Occlude = true;
    CHECK(Step() && Read().Target == Later && AI->GetDecision(Eye, Decision) && Decision.FactsRevision == Last);
    CHECK(Perception.GetLastStats().VisibilityChecks && !Perception.GetLastStats().FactWrites);

    // The project can write a bit while perception also owns a contribution to that bit.
    R.GetComponent<FAgent>(Eye)->Facts = Project | Seen;
    Frozen.clear();
    CHECK(Step() && !Read().Target.IsValid() && Agent().PerceptionFacts == 0 && Agent().Action == 20);
    CHECK(Agent().EffectiveFacts() == (Project | Seen));
    R.GetComponent<FAgent>(Eye)->Facts = Project;
    CHECK(!AI->GetDecision(Eye, Decision) && Step() && Agent().Action == 10);
    Frozen = {Later.Pack()};
    CHECK(Step() && Read().Target == Later && Agent().Action == 20);
    CHECK(R.DestroyEntity(Later));
    const auto Reused = Add(11, Pose<Dim>(1));
    CHECK(Reused.Index == Later.Index && Reused.Generation != Later.Generation);
    CHECK(Step() && !Read().Target.IsValid() && Agent().Action == 10);
    Frozen.push_back(Reused.Pack());
    CHECK(Step() && Read().Target == Reused && Read().TargetGuid.Low == 11);
    R.SetPartitionGroupActive(7, false);
    CHECK(Step() && !Read().Target.IsValid() && !Agent().PerceptionFacts && Agent().Action == 10);
    R.SetPartitionGroupActive(7, true);
    CHECK(Perception.SetSources({}) && Step() && Read().Target == Reused);
    R.SetPartitionGroupActive(3, false);
    CHECK(Step() && !Read().Target.IsValid() && !Agent().PerceptionFacts && !AI->GetDecision(Eye, Decision));
    R.SetPartitionGroupActive(3, true);
    CHECK(Step() && Read().Target == Reused && Agent().Action == 20);
    CHECK(R.RemoveComponent<FTarget>(Reused) && Step() && Read().Target == Earlier);
    CHECK(R.RemoveComponent<FWorld>(Eye) && Step() && !Read().Target.IsValid() && !Agent().PerceptionFacts);
    CHECK(R.AddComponent(Eye, Pose<Dim>(0)) && Step() && Read().Target == Earlier);
    CHECK(R.RemoveComponent<FSensor>(Eye) && Step() && Agent().Action == 10 && !Agent().PerceptionFacts);
    CHECK(R.AddComponent(Eye, Sensor) && Step() && Agent().Action == 20);
    CHECK(R.RemoveComponent<FAgent>(Eye) && Step() && !Read().Target.IsValid());
    CHECK(R.AddComponent(Eye, FAgent{Behavior, Project}) && Step() && Agent().Action == 20);
    CHECK(Game.DetachExternalFeature(&Perception) && !Read().Target.IsValid() && !Agent().PerceptionFacts);
    CHECK(!AI->GetDecision(Eye, Decision) && Step() && Agent().Action == 10 && Agent().Facts == Project);
    CHECK(Game.AttachExternalFeature(&Perception) && Step() && Agent().Action == 20);
    CHECK(R.DestroyEntity(Eye) && Step() && AI->GetWorld()->GetActiveAgentCount() == 0);
    return true;
}

bool Budget()
{
    TGameplayFramework<D3> Game;
    auto* AI = Game.AddFeature<FAIFeature>(FAIWorldDesc{.ThinkBudgetMs = 0, .MaxDecisionsPerTick = 1});
    CHECK(AI && Game.AddFeature<FAIPerceptionFeature>() && Game.Initialize() && Register(*AI));
    auto& R = Game.GetRegistry();
    const auto Target = R.CreateEntity(FEntityGuidComponent{{1, 3}}, FTarget{}, Pose<D3>(1));
    constexpr FSensor Sensor{.Range = 2, .TargetFacts = Seen};
    auto A = R.CreateEntity(FAgent{Behavior, Project}, Sensor, Pose<D3>(0));
    auto B = R.CreateEntity(FAgent{Behavior, Project}, Sensor, Pose<D3>(0));
    FAIDecision First, Second;
    CHECK(Game.Tick({}) == EResult::Success && AI->GetDecision(A, First) && AI->GetDecision(B, Second));
    CHECK(AI->GetWorld()->GetLastTickStats().Evaluated == 1 && First.HasConsumedFacts() != Second.HasConsumedFacts());
    if (Second.HasConsumedFacts()) { std::swap(A, B); }
    CHECK(R.DestroyEntity(Target) && Game.Tick({}) == EResult::Success);
    CHECK(AI->GetDecision(A, First) && AI->GetDecision(B, Second));
    CHECK(!First.HasConsumedFacts() && First.Action == 20 && Second.HasConsumedFacts() && Second.Action == 10);
    CHECK(Second.FactsRevision == 2 && Second.Revision == 1 && !R.GetComponentConst<FSensor>(A)->Target.IsValid());
    CHECK(Game.Tick({}) == EResult::Success && AI->GetDecision(A, First) && First.HasConsumedFacts() && First.Action == 10);
    return true;
}

template <ESpaceDimType Dim>
bool Spatial()
{
    // Both the scene index and the AI are real selected providers. Only the project
    // query adapter connects them. The first pass publishes the initial index.
    TGameplayFramework<Dim> Game;
    constexpr unsigned Count = Dim == D3 ? 4096 : 16;
    auto* Scene = Game.template AddFeature<TSceneFeature<Dim>>(
        FSceneFeatureDesc{.bSpatialIndex = true, .OriginPolicy = ELwcPolicyType::TileRebase});
    auto* AI = Game.template AddFeature<FAIFeature>(FAIWorldDesc{.MaxAgents = Count, .ThinkBudgetMs = 0});
    auto* Perception = Game.template AddFeature<FAIPerceptionFeature>();
    CHECK(Scene && AI && Perception && Game.Initialize() && Register(*AI) && Scene->GetSpatialIndex());
    IECSRegistry& R = Game.GetRegistry();
    bool Visible = true;
    FAIPerceptionSources Sources;
    Sources.Query = [Scene](FEntity, const FVec3& Center, float Radius, auto& Out)
    {
        const auto* Index = Scene->GetSpatialIndex();
        if (!Index) { return false; }
        Index->QuerySphere(Center, Radius, Out);
        return true;
    };
    Sources.Visible = [&](FEntity, FEntity) { return Visible; };
    CHECK(Perception->SetSources(std::move(Sources)));
    constexpr FSensor Sensor{.Range = 2, .TargetFacts = Seen};
    std::vector<FEntity> Observers, Targets;
    for (unsigned I = 0; I < Count; ++I)
    {
        const double X = (I % 64) * 8, Y = (I / 64) * 8;
        const auto Target = Scene->SpawnNode({2, I}, Pose<Dim>(X + 1, Y).Absolute);
        const auto Eye = R.CreateEntity(FAgent{Behavior, Project}, Sensor, Pose<Dim>(X, Y));
        CHECK(Target.IsValid() && Eye.IsValid() && R.AddComponent(Target, FTarget{}));
        Targets.push_back(Target);
        Observers.push_back(Eye);
    }
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 1.0 / 60.0;
    const auto Step = [&] { ++Frame.FrameNumber; return Game.Tick(Frame) == EResult::Success; };
    CHECK(Step() && Perception->GetLastStats().Candidates == 0);
    Frame.FocusWorldPos = {200000, 0, 0};
    CHECK(Step() && Scene->GetOriginTracker().GetState().RebaseCount && Perception->GetLastStats().Hits == Count);
    Frame.FocusWorldPos = {};
    CHECK(Step() && Perception->GetLastStats().Hits == Count && Perception->GetLastStats().FactWrites == 0);
    const auto CheckRows = [&]()
    {
        for (unsigned I = 0; I < Count; ++I)
        {
            const auto* C = R.GetComponentConst<FSensor>(Observers[I]);
            const auto* A = R.GetComponentConst<FAgent>(Observers[I]);
            CHECK(C->Target == (Visible ? Targets[I] : FEntity{}) && C->DistanceSquared == (Visible ? 1 : 0));
            CHECK(A->Action == (Visible ? 20u : 10u) && A->Facts == Project);
        }
        return true;
    };
    CHECK(CheckRows());
    if constexpr (Dim == D3)
    {
        using FTime = std::chrono::steady_clock;
        constexpr std::size_t Rounds = 64;
        std::array<double, Rounds> Unchanged{}, Changed{};
        const auto Sample = [&](double& Elapsed, bool Toggle)
        {
            if (Toggle) { Visible = !Visible; }
            const auto Start = FTime::now();
            CHECK(Step());
            Elapsed = std::chrono::duration<double, std::micro>(FTime::now() - Start).count();
            const auto Stats = Perception->GetLastStats();
            CHECK(Stats.Sensors == Count && Stats.Candidates == Count && Stats.VisibilityChecks == Count);
            CHECK(Stats.Hits == (Visible ? Count : 0) && Stats.FactWrites == (Toggle ? Count : 0));
            CHECK(AI->GetLastSyncStats().Evaluated == (Toggle ? Count : 0));
            return CheckRows();
        };
        for (std::size_t I = 0; I < Rounds; ++I)
        {
            CHECK(Sample(Unchanged[I], false) && Sample(Changed[I], true));
            // Each state has outgoing rules. Drain the backend's one post-transition
            // evaluation outside the steady-state measurement.
            CHECK(Step() && !Perception->GetLastStats().FactWrites && AI->GetLastSyncStats().Evaluated == Count);
        }
        std::sort(Unchanged.begin(), Unchanged.end());
        std::sort(Changed.begin(), Changed.end());
        std::printf("AIPerception spatial + AI %u sensors %u targets %zu rounds stable/changed us "
            "p50=%.2f/%.2f p95=%.2f/%.2f candidates=%zu\n", Count, Count, Rounds, Unchanged[31],
            Changed[31], Unchanged[60], Changed[60], Perception->GetLastStats().Candidates);
    }
    for (const auto Target : Targets) { CHECK(Scene->DestroyNode(Target)); }
    CHECK(Step() && !Perception->GetLastStats().Hits && Perception->GetLastStats().FactWrites == Count);
    CHECK(Step() && !Perception->GetLastStats().Candidates && AI->GetLastSyncStats().Evaluated == Count);
    CHECK(Step() && !AI->GetLastSyncStats().Evaluated);
    return true;
}

#else
// No AI or Scene feature. A failed batch must not publish even the first valid result.
bool Failure(bool Throw)
{
    FAIPerceptionFeature Perception;
    TGameplayFramework<D3> Game;
    CHECK(Game.AttachExternalFeature(&Perception) && Game.Initialize());
    auto& R = Game.GetRegistry();
    const auto Target = R.CreateEntity(FEntityGuidComponent{{0, 1}}, FTarget{}, Pose<D3>(1));
    const auto Add = [&] { return R.CreateEntity(FAgent{Behavior, Project}, FSensor{.Range = 4, .TargetFacts = Seen}, Pose<D3>(0)); };
    const auto A = Add(), B = Add();
    CHECK(Target.IsValid() && A.IsValid() && B.IsValid() && Game.Tick({}) == EResult::Success);
    unsigned Calls = 0;
    auto Held = std::make_shared<int>(1);
    std::weak_ptr<int> Life = Held;
    CHECK(Perception.SetSources({[&, Held](FEntity, const FVec3&, float, auto&)
    {
        if (++Calls == 1) { return true; }
        if (Throw) { throw std::runtime_error("query"); }
        return false;
    }, {}}));
    Held.reset();
    CHECK(!Life.expired() && Game.Tick({}) == EResult::FeatureFailed && Calls == 2);
    CHECK(Perception.GetLastStats().Sensors == 0);
    for (const auto E : {A, B})
    {
        CHECK(R.GetComponentConst<FSensor>(E)->Target == Target);
        CHECK(R.GetComponentConst<FAgent>(E)->EffectiveFacts() == (Seen | Project));
    }
    Game.Shutdown();
    CHECK(Life.expired());
    return true;
}
#endif

class FAIPerceptionTests final : public FEngineBase
{
    int OnRun() override
    {
#if defined(MAHO_TEST_PERCEPTION_ECS_ONLY)
        return Failure(false) && Failure(true) ? 0 : 1;
#else
        if (!Exercise<D2>() || !Exercise<D25>() || !Exercise<D3>() || !Budget())
        {
            return 1;
        }
        return Spatial<D2>() && Spatial<D25>() && Spatial<D3>() ? 0 : 1;
#endif
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FAIPerceptionTests)
