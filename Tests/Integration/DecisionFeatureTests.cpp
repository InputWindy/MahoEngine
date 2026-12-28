// Copyright (c) 2026 Maho Engine contributors.
#include <AIFeature/AIFeature.h>
#include <AnimationFeature/AnimationFeature.h>
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

namespace
{
using namespace Maho;
using EResult = EGameplayTickResult;
#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "DecisionFeatures line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

constexpr auto D2 = ESpaceDimType::Space2D;
constexpr auto D25 = ESpaceDimType::Space2_5D;
constexpr auto D3 = ESpaceDimType::Space3D;
constexpr FAssetGuid Behavior{1, 1}, Alternate{1, 2}, Idle{2, 1}, Run{2, 2}, Rig{2, 3};
constexpr FAnimSpriteKey IdleFrames[]{{0, 11}, {0.25f, 22}, {0.75f, 33}};
constexpr FAnimSpriteKey RunFrames[]{{0, 44}, {0.25f, 55}};

bool Register(FAIFeature& AI, FAnimationFeature& Animation)
{
    const FAITransition Wake[]{{1, 1, 0}};
    const FAITransition Sleep[]{{0, 0, 1}};
    const FAIStateDesc States[]{{10, Wake}, {20, Sleep}};
    const FAIStateDesc Other[]{{30, {}}, {40, {}}};
    return AI.RegisterProgram(Behavior, States) && AI.RegisterProgram(Alternate, Other)
        && Animation.RegisterClip(Idle, {1, {}, {}, IdleFrames})
        && Animation.RegisterClip(Run, {1, {}, {}, RunFrames});
}

bool WorldCounts(std::size_t Count)
{
    auto AI = GetAIService();
    auto Animation = GetAnimationService();
    return AI && Animation && AI->GetWorldCount() == Count && Animation->GetWorldCount() == Count;
}

template <ESpaceDimType Dim>
bool Exercise()
{
    FAIFeature AI;
    FAnimationFeature Animation;
    TGameplayFramework<Dim> Game;
    CHECK(Game.AttachExternalFeature(&AI) && Game.AttachExternalFeature(&Animation));
    CHECK(!AI.GetWorld() && !Animation.GetWorld());
    CHECK(Game.Initialize({"Actors"}) && WorldCounts(1));
    CHECK(!Game.template AddFeature<FAIFeature>() && !Game.template AddFeature<FAnimationFeature>());
    CHECK(AI.GetWorld()->GetName() == "Actors.AI" && Animation.GetWorld()->GetName() == "Actors.Animation");
    CHECK(AI.GetWorld()->GetDimension() == Dim && Animation.GetWorld()->GetDimension() == Dim);
    CHECK(!AI.RegisterProgram(Behavior, {}) && !Animation.RegisterClip(Idle, {}));
    CHECK(Register(AI, Animation) && !Register(AI, Animation));
    CHECK(!Animation.RegisterClip(Idle, {1, {}, {}, IdleFrames}));

    IECSRegistry& R = Game.GetRegistry();
    const auto E = R.CreateEntity(FAIAgentComponent{Behavior, 1}, FAnimationComponent{Idle});
    CHECK(E.IsValid());
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.125;
    auto Step = [&] { ++Frame.FrameNumber; return Game.Tick(Frame) == EResult::Success; };
    CHECK(Step());
    auto Agent = [&]() -> const auto& { return *R.GetComponentConst<FAIAgentComponent>(E); };
    auto Anim = [&]() -> const auto& { return *R.GetComponentConst<FAnimationComponent>(E); };
    CHECK(Agent().Revision == 2 && Agent().Action == 20 && Agent().State == 1);
    CHECK(Anim().bHasSprite && Anim().SpriteFrame == 11 && Anim().TimeSeconds == 0.125);
    CHECK(!AI.UnregisterProgram(Behavior) && !Animation.UnregisterClip(Idle));
    R.GetComponent<FAIAgentComponent>(E)->Facts = 0;
    R.GetComponent<FAnimationComponent>(E)->bPaused = true;
    CHECK(Step() && Agent().Action == 10 && Agent().Revision == 3);
    CHECK(Anim().TimeSeconds == 0.125);
    ++R.GetComponent<FAIAgentComponent>(E)->Request;
    CHECK(Step() && Agent().Action == 10 && Agent().Revision == 1);
    auto* A = R.GetComponent<FAIAgentComponent>(E);
    A->Program = Alternate;
    A->InitialState = 1;
    auto* P = R.GetComponent<FAnimationComponent>(E);
    P->bPaused = false;
    P->Clip = Run;
    P->BlendSeconds = 0.5;
    CHECK(Step() && Agent().Action == 40 && Agent().Revision == 1 && AI.UnregisterProgram(Behavior));
    CHECK(Anim().BlendAlpha == 0.25f && Anim().SpriteFrame == 22);
    CHECK(!Animation.UnregisterClip(Idle));
    CHECK(Step() && Anim().BlendAlpha == 0.5f && Anim().SpriteFrame == 55);
    CHECK(Step() && Step() && Animation.UnregisterClip(Idle));
    P = R.GetComponent<FAnimationComponent>(E);
    P->bLoop = false;
    P->StartSeconds = 0.75;
    P->Rate = 2;
    CHECK(Step() && Anim().bFinished && Anim().TimeSeconds == 1);
    R.GetComponent<FAnimationComponent>(E)->Rate = -1;
    CHECK(Step() && !Anim().bFinished && Anim().TimeSeconds == 0.875);
    R.GetComponent<FAnimationComponent>(E)->StartSeconds = 0.25;
    CHECK(Step() && Anim().TimeSeconds == 0.125);
    CHECK(R.RemoveComponent<FAnimationComponent>(E));
    CHECK(R.AddComponent(E, FAnimationComponent{Run}));
    CHECK(Step() && Anim().TimeSeconds == 0.125);
    CHECK(R.RemoveComponent<FAnimationComponent>(E) && R.AddComponent(E, FAnimationComponent{Run}));
    CHECK(Step() && Anim().TimeSeconds == 0.25);
    ++R.GetComponent<FAnimationComponent>(E)->Request;
    CHECK(Step() && Anim().TimeSeconds == 0.125);
    CHECK(R.RemoveComponent<FAIAgentComponent>(E) && R.RemoveComponent<FAnimationComponent>(E));
    CHECK(Step() && AI.UnregisterProgram(Alternate) && Animation.UnregisterClip(Run));
    CHECK(AI.GetWorld()->GetActiveAgentCount() == 0 && Animation.GetWorld()->GetInstanceCount() == 0);

    CHECK(Register(AI, Animation));
    CHECK(R.AddComponent(E, FAIAgentComponent{Behavior, 0}) && R.AddComponent(E, FAnimationComponent{Idle}));
    CHECK(Step() && Agent().Action == 10 && Anim().TimeSeconds == 0.125);
    CHECK(Game.DetachExternalFeature(&Animation));
    FAnimWorldDesc Bad{};
    Bad.MaxInstances = 0;
    CHECK(!Game.template AddFeature<FAnimationFeature>(Bad));
    CHECK(Game.IsInitialized() && Game.GetFeatureCount() == 1 && AI.GetWorld() && Step());
    CHECK(Game.DetachExternalFeature(&AI));
    CHECK(WorldCounts(0) && R.IsAlive(E) && !AI.GetWorld() && !Animation.GetWorld());
    CHECK(Game.AttachExternalFeature(&AI) && Game.AttachExternalFeature(&Animation));
    CHECK(Register(AI, Animation) && Step() && Anim().TimeSeconds == 0.125);
    CHECK(R.DestroyEntity(E));
    CHECK(Step() && !AI.GetWorld()->GetActiveAgentCount() && !Animation.GetWorld()->GetInstanceCount());
    return true;
}

bool TestFactConsumption()
{
    FAIWorldDesc Limits{};
    Limits.MaxAgents = 2;
    Limits.ThinkBudgetMs = 0;
    Limits.MaxDecisionsPerTick = 1;
    TGameplayFramework<D3> Game;
    auto* AI = Game.AddFeature<FAIFeature>(Limits);
    CHECK(AI && Game.Initialize());
    const FAIStateDesc Constant[]{{70, {}}};
    CHECK(AI->RegisterProgram(Behavior, Constant));
    auto& World = *AI->GetWorld();
    const auto Program = World.CreateProgram(Constant);
    const auto Direct = World.CreateAgent(Program);
    CHECK(Direct.IsValid());
    auto& R = Game.GetRegistry();
    const auto E = R.CreateEntityInPartition(7, FAIAgentComponent{Behavior, 2});
    FAIDecision D{};
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.125;
    const auto Step = [&] { return Game.Tick(Frame) == EResult::Success; };
    CHECK(E.IsValid() && !AI->GetDecision(E, D));
    CHECK(Step() && AI->GetDecision(E, D) && D.Action == 70 && !D.HasConsumedFacts());
    const auto First = D.Agent;
    CHECK(First.IsValid() && First.Index != Direct.Index && D.FactsRevision == 1 && !D.ConsumedFactsRevision);
    CHECK(Step() && AI->GetDecision(E, D) && D.HasConsumedFacts() && D.EvaluatedAt == 0.25);

    // A direct user occupies this tick's one admission. The component output remains unchanged.
    CHECK(World.SetFacts(Direct, 1));
    R.GetComponent<FAIAgentComponent>(E)->Facts = 3;
    CHECK(!AI->GetDecision(E, D) && D.Agent == First && D.FactsRevision == 1);
    CHECK(Step() && AI->GetDecision(E, D) && !D.HasConsumedFacts());
    CHECK(D.FactsRevision == 2 && D.ConsumedFactsRevision == 1 && D.Revision == 1);
    const auto Baseline = R.GetWriteVersion();
    CHECK(Step() && AI->GetDecision(E, D) && D.HasConsumedFacts());
    CHECK(D.Agent == First && D.ConsumedFactsRevision == 2 && D.Action == 70 && D.Revision == 1);
    CHECK(D.EvaluatedAt == 0.5 && R.Query().WithChangedSinceVersion<FAIAgentComponent>(Baseline).Count() == 0);

    ++R.GetComponent<FAIAgentComponent>(E)->Request;
    CHECK(!AI->GetDecision(E, D) && Step() && AI->GetDecision(E, D));
    CHECK(D.Agent != First && D.HasConsumedFacts() && D.FactsRevision == 1 && D.Revision == 1);
    const auto Second = D.Agent;
    R.SetPartitionGroupActive(7, false);
    CHECK(!AI->GetDecision(E, D) && Step() && !AI->GetDecision(E, D));
    R.SetPartitionGroupActive(7, true);
    CHECK(!AI->GetDecision(E, D) && Step() && AI->GetDecision(E, D) && D.Agent != Second);
    CHECK(R.DestroyPartitionGroup(7) == 1 && !AI->GetDecision(E, D));
    CHECK(Step() && World.DestroyAgent(Direct) && World.DestroyProgram(Program));
    return true;
}

bool TestRig()
{
    TGameplayFramework<D3> Game;
    auto* Animation = Game.AddFeature<FAnimationFeature>();
    CHECK(Animation && Game.Initialize());
    auto& R = Game.GetRegistry();
    {
        std::array<FSkeletonBoneDesc, 1> Bones{};
        Bones[0].Name = "root";
        FAnimationChannelData Track;
        Track.BoneName = "root";
        Track.PositionKeys = {{0, {0, 0, 0}}, {1, {4, 0, 0}}};
        CHECK(Animation->RegisterClip(Rig, {1, Bones, {&Track, 1}, {}}));
    }
    const auto E = R.CreateEntityInPartition(9, FAnimationComponent{Rig});
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.25;
    FAnimBonePose Bone{};
    CHECK(E.IsValid() && !Animation->CopyPose(E, {&Bone, 1}));
    CHECK(Game.Tick(Frame) == EResult::Success && Animation->CopyPose(E, {&Bone, 1}));
    CHECK(std::abs(Bone.Position.X - 1.0f) < 1e-6f && R.GetComponentConst<FAnimationComponent>(E)->BoneCount == 1);
    auto* Input = R.GetComponent<FAnimationComponent>(E);
    Input->BlendSeconds = 1;
    CHECK(Animation->CopyPose(E, {&Bone, 1})); // Future clip switch only.
    Bone.Position.X = -1;
    Input->bLoop = false;
    CHECK(!Animation->CopyPose(E, {&Bone, 1}));
    Input->bLoop = true;
    Input->Rate = 2;
    CHECK(!Animation->CopyPose(E, {&Bone, 1}));
    Input->Rate = 1;
    Input->bPaused = true;
    CHECK(!Animation->CopyPose(E, {&Bone, 1}));
    Input->bPaused = false;
    ++Input->Request;
    CHECK(!Animation->CopyPose(E, {&Bone, 1}));
    --Input->Request;
    Input->StartSeconds = 0.5;
    CHECK(!Animation->CopyPose(E, {&Bone, 1}) && Bone.Position.X == -1);
    Frame.DeltaTime = 0;
    CHECK(Game.Tick(Frame) == EResult::Success && Animation->CopyPose(E, {&Bone, 1}));
    CHECK(Bone.Position.X == 2.0f);
    R.SetPartitionGroupActive(9, false);
    CHECK(!Animation->CopyPose(E, {&Bone, 1}) && Game.Tick(Frame) == EResult::Success);
    CHECK(Animation->GetWorld()->GetInstanceCount() == 0 && Animation->UnregisterClip(Rig));
    CHECK(Bone.Position.X == 2.0f);
    return true;
}

bool TestDirectAndCapacity()
{
    FAIWorldDesc Limits{};
    Limits.MaxAgents = 1;
    FAnimWorldDesc AnimationLimits{};
    AnimationLimits.MaxInstances = 1;
    TGameplayFramework<D2> Game;
    auto* AI = Game.AddFeature<FAIFeature>(Limits);
    auto* Animation = Game.AddFeature<FAnimationFeature>(AnimationLimits);
    CHECK(AI && Animation && Game.Initialize() && Register(*AI, *Animation));
    auto& Agents = *AI->GetWorld();
    auto& Players = *Animation->GetWorld();
    const FAITransition Wake[]{{1, 1, 0}};
    const FAIStateDesc States[]{{10, Wake}, {20, {}}};
    const auto Program = Agents.CreateProgram(States);
    const auto Clip = Players.RegisterClip({1, {}, {}, RunFrames});
    const auto Agent = Agents.CreateAgent(Program, 1);
    const auto Instance = Players.CreateInstance(Clip);
    CHECK(Agent.IsValid() && Instance.IsValid());
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.25;
    CHECK(Game.Tick(Frame) == EResult::Success);
    FAIDecision Decision{};
    FAnimPlaybackState Playback{};
    CHECK(Agents.GetDecision(Agent, Decision) && Decision.Action == 20);
    CHECK(Players.GetPlayback(Instance, Playback) && Playback.SpriteFrame == 55);

    // The animation slot is occupied by an independent instance. The failed binding cannot
    // steal its slot or prevent the already-created AI agent from being reclaimed at shutdown.
    CHECK(Agents.DestroyAgent(Agent) && Agents.DestroyProgram(Program));
    CHECK(Game.GetRegistry().CreateEntity(FAIAgentComponent{Behavior}, FAnimationComponent{Idle}).IsValid());
    CHECK(Game.Tick(Frame) == EResult::FeatureFailed && Game.GetFailedFeatureName() == "Animation");
    CHECK(Players.GetPlayback(Instance, Playback) && Playback.TimeSeconds == 0.25);
    CHECK(Agents.GetActiveAgentCount() == 1 && Players.GetInstanceCount() == 1);
    Game.Shutdown();
    CHECK(WorldCounts(0));
    AI = Game.AddFeature<FAIFeature>(Limits);
    Animation = Game.AddFeature<FAnimationFeature>(AnimationLimits);
    CHECK(AI && Animation && Game.Initialize() && Register(*AI, *Animation));
    CHECK(Game.GetRegistry().CreateEntity(FAIAgentComponent{Behavior}).IsValid());
    CHECK(Game.GetRegistry().CreateEntity(FAIAgentComponent{Behavior}).IsValid());
    CHECK(Game.Tick(Frame) == EResult::FeatureFailed && Game.GetFailedFeatureName() == "AI");
    Game.Shutdown();
    return WorldCounts(0);
}

bool TestRollbackAndIsolation(FTaskSystem& Tasks)
{
    FAIFeature AI;
    FAnimWorldDesc Bad{};
    Bad.MaxInstances = 0;
    TGameplayFramework<D3> Game;
    CHECK(Game.AttachExternalFeature(&AI) && Game.AddFeature<FAnimationFeature>(Bad));
    CHECK(!Game.Initialize() && !AI.GetWorld() && WorldCounts(0));
    CHECK(Game.AttachExternalFeature(&AI));
    auto* Animation = Game.AddFeature<FAnimationFeature>();
    CHECK(Animation && Game.Initialize() && Register(AI, *Animation));

    TGameplayFramework<D3> Other;
    auto* OtherAI = Other.AddFeature<FAIFeature>();
    auto* OtherAnim = Other.AddFeature<FAnimationFeature>();
    CHECK(OtherAI && OtherAnim && Other.Initialize() && WorldCounts(2));
    CHECK(Register(*OtherAI, *OtherAnim));
    auto& R = Game.GetRegistry();
    const auto E = R.CreateEntity(FAIAgentComponent{Behavior}, FAnimationComponent{Idle});
    const auto Neighbor = Other.GetRegistry().CreateEntity(FAIAgentComponent{Behavior}, FAnimationComponent{Idle});
    CHECK(E.IsValid() && Neighbor.IsValid() && E != Neighbor);

    // The feature must join a declared ECS write before evaluating its backend.
    FGameplayFrameParams Frame{};
    Frame.Tasks = &Tasks;
    Frame.FrameNumber = Tasks.Frame() + 1;
    Frame.DeltaTime = 0.125;
    Tasks.Advance(Frame.FrameNumber);
    const auto Writer = R.Query().ScheduleParallel(Tasks, "DecisionFeatures.Inputs",
        [](FAIAgentComponent& Agent, FAnimationComponent& Clip) { Agent.Facts = 1; Clip.Rate = 2; });
    CHECK(Writer.IsValid() && Game.Tick(Frame) == EResult::Success);
    CHECK(R.GetComponentConst<FAIAgentComponent>(E)->Action == 20);
    CHECK(R.GetComponentConst<FAnimationComponent>(E)->SpriteFrame == 22);
    CHECK(OtherAI->GetWorld()->GetActiveAgentCount() == 0 && OtherAnim->GetWorld()->GetInstanceCount() == 0);
    CHECK(Other.Tick({}) == EResult::Success);
    CHECK(Other.GetRegistry().GetComponentConst<FAIAgentComponent>(Neighbor)->Action == 10);

    // A failed input latches the affected world. Its sibling and the services stay usable.
    R.GetComponent<FAIAgentComponent>(E)->Program = {};
    CHECK(Game.Tick({}) != EResult::Success);
    R.GetComponent<FAIAgentComponent>(E)->Program = Behavior;
    FAIDecision Last{};
    CHECK(!AI.GetDecision(E, Last));
    CHECK(Game.Tick({}) != EResult::Success);
    Game.Shutdown();
    CHECK(!AI.GetWorld() && WorldCounts(1) && Other.Tick({}) == EResult::Success);
    Other.GetRegistry().GetComponent<FAnimationComponent>(Neighbor)->Rate = std::numeric_limits<float>::quiet_NaN();
    CHECK(Other.Tick({}) != EResult::Success);
    Other.Shutdown();
    return WorldCounts(0);
}

bool Stress()
{
    constexpr std::uint32_t Count = 4096;
    FAIWorldDesc Limits{};
    Limits.MaxAgents = Count;
    Limits.ThinkBudgetMs = 0;
    FAnimWorldDesc AnimationLimits{};
    AnimationLimits.MaxInstances = Count;
    TGameplayFramework<D2> Game;
    auto* AI = Game.AddFeature<FAIFeature>(Limits);
    auto* Animation = Game.AddFeature<FAnimationFeature>(AnimationLimits);
    CHECK(AI && Animation && Game.Initialize() && Register(*AI, *Animation));
    auto& R = Game.GetRegistry();
    R.SetPartitionGroupActive(2, false);
    std::array<FEntity, Count> Actors{};
    for (std::uint32_t I = 0; I < Count; ++I)
    {
        for (const auto Group : {1u, 2u})
        {
            const auto Entity = R.CreateEntityInPartition(Group, FAIAgentComponent{Behavior}, FAnimationComponent{Idle});
            CHECK(Entity.IsValid());
            if (Group == 1) { Actors[I] = Entity; }
        }
    }

    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.125;
    auto Step = [&]()
    {
        ++Frame.FrameNumber;
        return Game.Tick(Frame) == EResult::Success;
    };
    CHECK(Step());
    auto Full = [&]()
    {
        return AI->GetWorld()->GetActiveAgentCount() == Count && Animation->GetWorld()->GetInstanceCount() == Count;
    };
    CHECK(Full());
    for (std::uint32_t K = 0; K < 8; ++K)
    {
        R.SetPartitionGroupActive(1, K % 2 != 0);
        R.SetPartitionGroupActive(2, K % 2 == 0);
        CHECK(Step() && Full());
    }

    constexpr std::size_t Rounds = 64;
    using FClock = std::chrono::steady_clock;
    std::array<double, Rounds> Active{}, IdleTimes{};
    auto Measure = [&](double& Sample)
    {
        const auto Begin = FClock::now();
        const bool OK = Step();
        Sample = std::chrono::duration<double, std::micro>(FClock::now() - Begin).count();
        return OK;
    };

    for (std::size_t I = 0; I < Rounds; ++I)
    {
        R.Query().ForEach([I](FAIAgentComponent& C) { C.Facts = 1u - I % 2; });
        CHECK(Measure(Active[I]) && AI->GetWorld()->GetLastTickStats().Changed == Count);
    }
    std::size_t Verified = 0;
    R.Query().ForEach([&](const FAIAgentComponent& C, FAnimationComponent& Clip)
    {
        if (C.Action == 10 && C.Revision == 1 + Rounds && Clip.TimeSeconds == 0.125) { ++Verified; }
        Clip.bPaused = true;
    });
    CHECK(Verified == Count && Step());
    const auto Baseline = R.GetWriteVersion();
    for (auto& Sample : IdleTimes)
    {
        CHECK(Measure(Sample) && AI->GetWorld()->GetLastTickStats().Evaluated == 0);
    }
    // Clock writes do not imply dirty components. Sleeping actors should not pollute ECS change sets.
    CHECK(R.Query().WithChangedSinceVersion<FAIAgentComponent>(Baseline).Count() == 0);
    CHECK(R.Query().WithChangedSinceVersion<FAnimationComponent>(Baseline).Count() == 0);
    std::sort(Active.begin(), Active.end());
    std::sort(IdleTimes.begin(), IdleTimes.end());
    std::printf("DecisionFeatures %u actors, %zu full gameplay ticks us, active p50=%.2f p95=%.2f, "
        "idle p50=%.2f p95=%.2f\n", Count, Rounds, Active[32], Active[60], IdleTimes[32], IdleTimes[60]);

    // Reading progress is opt-in and must not invalidate an ECS chunk or submit more work.
    const auto BeforeReads = R.GetWriteVersion();
    std::array<double, 128> ReadTimes{};
    for (auto& Sample : ReadTimes)
    {
        const auto Begin = FClock::now();
        for (const auto Entity : Actors)
        {
            FAIDecision Decision;
            CHECK(AI->GetDecision(Entity, Decision) && Decision.HasConsumedFacts());
            CHECK(Decision.FactsRevision == 1 + Rounds && Decision.Action == 10);
        }
        Sample = std::chrono::duration<double, std::micro>(FClock::now() - Begin).count();
    }
    CHECK(R.GetWriteVersion() == BeforeReads);
    std::sort(ReadTimes.begin(), ReadTimes.end());
    std::printf("DecisionFeatures %u actors, %zu consumption read batches us, p50=%.2f p99=%.2f\n",
        Count, ReadTimes.size(), ReadTimes[64], ReadTimes[126]);

    // A full-capacity reactivation followed by a clear large enough to wrap the lifecycle ring.
    CHECK(R.DestroyPartitionGroup(1) == Count);
    R.SetPartitionGroupActive(2, true);
    CHECK(Step() && Full());
    R.Clear();
    CHECK(Step() && AI->GetWorld()->GetActiveAgentCount() == 0 && Animation->GetWorld()->GetInstanceCount() == 0);
    CHECK(AI->UnregisterProgram(Behavior) && Animation->UnregisterClip(Idle));
    return true;
}

bool SparseAndForcedFull()
{
    constexpr std::uint32_t Count = 16384;
    constexpr std::size_t Rounds = 128;
    struct FActors
    {
        TGameplayFramework<D2> Game;
        FAIFeature* AI = nullptr;
        FAnimationFeature* Anim = nullptr;
        std::vector<FEntity> Entities;
        FAIAgentHandle External;
    };
    FActors Sparse, Full;
    auto Initialize = [](FActors& Actors)
    {
        FAIWorldDesc Limits{};
        Limits.MaxAgents = Count + 1;
        Limits.ThinkBudgetMs = 0;
        FAnimWorldDesc AnimLimits{};
        AnimLimits.MaxInstances = Count;
        Actors.AI = Actors.Game.AddFeature<FAIFeature>(Limits);
        Actors.Anim = Actors.Game.AddFeature<FAnimationFeature>(AnimLimits);
        CHECK(Actors.AI && Actors.Anim && Actors.Game.Initialize());
        const FAITransition Wake[]{{1, 1, 0, 0.375}};
        const FAITransition Sleep[]{{0, 0, 1}};
        const FAIStateDesc States[]{{10, Wake}, {20, Sleep}};
        CHECK(Actors.AI->RegisterProgram(Behavior, States));
        CHECK(Actors.Anim->RegisterClip(Idle, {1, {}, {}, IdleFrames}));
        CHECK(Actors.Anim->RegisterClip(Run, {1, {}, {}, RunFrames}));
        auto& World = *Actors.AI->GetWorld();
        Actors.External = World.CreateAgent(World.CreateProgram(States));
        CHECK(Actors.External.IsValid());
        Actors.Entities.reserve(Count);
        for (std::uint32_t I = 0; I < Count; ++I)
        {
            FAnimationComponent Clip{Idle};
            Clip.bPaused = I % 2 == 0;
            Clip.bLoop = Clip.bPaused;
            Clip.StartSeconds = Clip.bPaused ? 0 : 0.875;
            Actors.Entities.push_back(Actors.Game.GetRegistry().CreateEntity(FAIAgentComponent{Behavior}, Clip));
            CHECK(Actors.Entities.back().IsValid());
        }
        return true;
    };
    CHECK(Initialize(Sparse) && Initialize(Full));
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.125;
    for (auto* Actors : {&Sparse, &Full})
    {
        CHECK(Actors->Game.Tick(Frame) == EResult::Success);
        CHECK(Actors->Anim->GetLastSyncStats().Evaluated == Count / 2);
    }
    const auto Compare = [&]
    {
        const auto& A = Sparse.Game.GetRegistry();
        const auto& B = Full.Game.GetRegistry();
        for (std::size_t Index = 0; Index < Count; ++Index)
        {
            const auto* X = A.GetComponentConst<FAIAgentComponent>(Sparse.Entities[Index]);
            const auto* Y = B.GetComponentConst<FAIAgentComponent>(Full.Entities[Index]);
            CHECK(X && Y && X->Action == Y->Action && X->State == Y->State && X->Revision == Y->Revision);
            const auto* U = A.GetComponentConst<FAnimationComponent>(Sparse.Entities[Index]);
            const auto* V = B.GetComponentConst<FAnimationComponent>(Full.Entities[Index]);
            CHECK(U && V && U->TimeSeconds == V->TimeSeconds && U->SpriteFrame == V->SpriteFrame
                && U->BlendAlpha == V->BlendAlpha && U->bFinished == V->bFinished
                && U->BoneCount == V->BoneCount && U->bHasSprite == V->bHasSprite);
        }
        return true;
    };
    using FClock = std::chrono::steady_clock;
    std::array<double, Rounds> ShortTimes{}, FullTimes{};
    std::size_t PeakInput = 0, PeakRead = 0;
    for (std::size_t I = 0; I < Rounds; ++I)
    {
        ++Frame.FrameNumber;
        for (auto* Actors : {&Sparse, &Full})
        {
            auto& Registry = Actors->Game.GetRegistry();
            const auto Focus = Actors->Entities[2];
            if (I % 8 == 0)
            {
                auto* Agent = Registry.GetComponent<FAIAgentComponent>(Focus);
                Agent->Facts ^= 1;
                auto* Clip = Registry.GetComponent<FAnimationComponent>(Focus);
                Clip->bPaused = false;
                Clip->Clip = Clip->Clip == Run ? Idle : Run;
                Clip->BlendSeconds = 0.25;
                CHECK(Actors->AI->GetWorld()->SetFacts(Actors->External, Agent->Facts));
            }
            // A full pass touches every input chunk without changing the input values.
            if (Actors == &Full) { Registry.Query().ForEach([](FAIAgentComponent&, FAnimationComponent&) {}); }
            const auto Begin = FClock::now();
            CHECK(Actors->Game.Tick(Frame) == EResult::Success);
            auto& Times = Actors == &Full ? FullTimes : ShortTimes;
            Times[I] = std::chrono::duration<double, std::micro>(FClock::now() - Begin).count();
        }
        const auto AI = Sparse.AI->GetLastSyncStats();
        const auto Anim = Sparse.Anim->GetLastSyncStats();
        CHECK(Full.AI->GetLastSyncStats().Readbacks == Count && Full.Anim->GetLastSyncStats().Readbacks == Count);
        CHECK(AI.RetirementChecks == 0 && Anim.RetirementChecks == 0 && AI.Evaluated <= 2);
        CHECK(Anim.Evaluated == 1 && Anim.WrittenRows == 1);
        CHECK(AI.WrittenRows <= 1 && AI.InputRows < Count && Anim.InputRows < Count);
        if (I == 1)
        {
            // Both timers fired without an ECS input edit. Only one decision belongs to ECS.
            CHECK(Sparse.AI->GetWorld()->GetLastTickStats().Changed == 2);
            CHECK(AI.InputRows == 0 && AI.Readbacks == 1 && AI.WrittenRows == 1);
        }
        if (I % 8)
        {
            CHECK(AI.InputRows == 0 && Anim.InputRows == 0 && AI.Readbacks <= 1 && Anim.Readbacks == 1);
        }
        PeakInput = std::max({PeakInput, AI.InputRows, Anim.InputRows});
        PeakRead = std::max({PeakRead, AI.Readbacks, Anim.Readbacks});
        CHECK(Compare());
    }
    CHECK(PeakInput <= Count / 8 && PeakRead <= Count / 8);
    std::sort(ShortTimes.begin(), ShortTimes.end());
    std::sort(FullTimes.begin(), FullTimes.end());
    std::printf("DecisionFeatures sparse/full %u actors %zu rounds us p50=%.2f/%.2f p99=%.2f/%.2f "
        "peak input=%zu read=%zu timer_read=1 timer_write=1 anim_evaluated=1\n", Count, Rounds,
        ShortTimes[64], FullTimes[64], ShortTimes[126], FullTimes[126], PeakInput, PeakRead);
    return true;
}

class FDecisionFeatureTests final : public FEngineBase
{
    int OnRun() override
    {
        if (!Exercise<D2>() || !Exercise<D25>() || !Exercise<D3>() || !TestFactConsumption() || !TestRig()) { return 1; }
        if (!WorldCounts(0) || !TestDirectAndCapacity() || !TestRollbackAndIsolation(TaskSystem())) { return 1; }
        if (!Stress() || !SparseAndForcedFull() || !WorldCounts(0)) { return 1; }
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FDecisionFeatureTests)
