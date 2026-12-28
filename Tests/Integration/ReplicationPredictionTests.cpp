// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <ReplicationFeature/PredictionMovement.h>
#include <ReplicationFeature/ReplicationFeature.h>

#include <chrono>
#include <cstdio>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using P = EPredictionResult;
using R = EReplicationResult;
using C = ECommandResult;
using Role = EReplicationRole;
using FId = std::uint64_t;
using FClock = std::chrono::steady_clock;

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "Prediction line %d: %s\n", \
    __LINE__, #__VA_ARGS__); return false; } } while (false)

bool Driver()
{
    TPredictionDriver<int, int> Value(10, 2);
    const auto Step = [](int& S, int Delta) { S += Delta; return S < 100; };
    const auto Yes = [](FId) noexcept { return true; };
    CHECK(Value.Predict(4, 5, Step, [](FId) noexcept { return false; }) == P::Failed);
    CHECK(!Value.Pending() && !Value.Last() && Value.Predicted() == 10);
    CHECK(Value.Predict(4, 5, Step, Yes) == P::Success);
    CHECK(Value.Predict(7, 2, Step, Yes) == P::Success);
    CHECK(Value.Predict(8, 2, Step, Yes) == P::Capacity && Value.Predicted() == 17);
    CHECK(Value.Correct(1, 0, 96, Step) == P::Failed && Value.Predicted() == 17 && !Value.Revision());
    CHECK(Value.Decisions({4, 7, 1}, Step) == P::Success); // 4 rejected, 7 accepted
    CHECK(Value.Predicted() == 12 && Value.Pending() == 1 && !Value.Through());
    CHECK(Value.Correct(1, 0, 20, Step) == P::Success && Value.Predicted() == 22);
    CHECK(Value.Correct(2, 2, 23, Step) == P::Success && !Value.Pending());
    CHECK(Value.Correct(2, 2, 9, Step) == P::Stale && Value.Predicted() == 23);
    CHECK(Value.Correct(3, 5, 40, Step) == P::Gap && Value.Last() == 5 && Value.Predicted() == 40);
    CHECK(Value.Predict(13, 3, Step, Yes) == P::Success && Value.Last() == 6);
    CHECK(Value.Decisions({4, 7, 0}, Step) == P::Success && Value.Predicted() == 43);
    return true;
}

template<ESpaceDimType Dim>
struct TFixed : TGameplayTraits<Dim> { static constexpr bool bUseFixedStep = true; };

template<std::size_t N>
struct TPair
{
    static constexpr auto Dim = N == 2 ? ESpaceDimType::Space2D : ESpaceDimType::Space3D;
    using FGame = TGameplayFramework<Dim, TFixed<Dim>>;
    using FState = TMovementState<N>;
    using FAxis = std::array<float, N>;
    FReplicationScope Scope{71, 1, 27};
    TMovementProtocol<N> Protocol{60};
    TMovementPrediction<N> Client{Protocol};
    FReplicationModel Authority{Role::Publisher}, Replica{Role::Subscriber, Scope.Observer};
    FGame A, B;
    FReplicationFeature* Tx = A.template AddFeature<FReplicationFeature>(Scope.World, Authority);
    FReplicationFeature* Rx = B.template AddFeature<FReplicationFeature>(Scope.World, Replica);
    FEntity Player;

    bool Start()
    {
        CHECK(Tx && Rx && Protocol.Bind(Authority, 1, 2, 3, [](const auto& Cmd, auto& Pose)
        {
            if (Cmd.Sequence == 1) Pose.Position[0] *= 0.5; // authority collision
            return Pose.Velocity[1] >= 0;
        }));
        CHECK(Protocol.Bind(Replica, 1, 2, 3));
        for (auto* Model : {&Authority, &Replica})
            CHECK(Model->Schema().AddCommand({4, "Ping", 1, {}}) && Model->Schema().Seal());
        CHECK(Authority.Handle("Ping", [](const auto&) { return EReplicationDecision::Accept; }));
        Scope.Schema = Authority.Schema().Version();
        CHECK(A.Initialize() && B.Initialize() && Tx->Open({Scope, Role::Publisher}) && Rx->Open({Scope, Role::Subscriber}));
        Player = A.GetRegistry().CreateEntity(FReplicationComponent{7, 1, Scope.Observer, 1}, FState{});
        CHECK(Player.IsValid() && Sync() && Client.Predicted());
        return true;
    }

    FState& Server() { return *A.GetRegistry().template GetComponent<FState>(Player); }
    const FState& Copy() { return *B.GetRegistry().template GetComponentConst<FState>(Replica.Resolve(7)); }
    FCommandOutbox& Out() { return *Rx->Commands(Scope); }
    bool Tick(FGame& W) { return W.Tick({}) == EGameplayTickResult::Success; }
    bool Build() { return Tx->Publish(A, Scope, 4096) == R::Success; }
    bool Apply(P Expected = P::Success)
    {
        auto Packet = Tx->State(Scope)->Packet();
        CHECK(Rx->Apply(B, Scope, Packet) == R::Success && Rx->Apply(B, Scope, Packet) == R::Duplicate);
        CHECK(Client.Sync(Replica, B.GetRegistry(), Scope, 7) == Expected);
        CHECK(Tx->Confirm(Scope, Rx->State(Scope)->Ack()) == R::Success);
        return true;
    }
    bool Sync(P Expected = P::Success) { return Build() && Apply(Expected); }
    bool Submit(FAxis Axis)
    {
        return Tick(B) && Client.Submit(Replica, B.GetRegistry(), Axis) == C::Success;
    }
    bool Receive(std::size_t I = 0) { return Tx->ReceiveCommand(Scope, Out().Packet(I)) == C::Success; }
    bool Decide() { return Tx->DecideNext(A, Scope); }
    bool Receipt(bool Accepted)
    {
        const auto Bytes = Tx->Received(Scope)->Receipt();
        FCommandDecisions New;
        CHECK(Rx->ConfirmCommands(Scope, Bytes, New) == C::Success && New.Accepted(New.Last) == Accepted);
        CHECK(Client.Decisions(Scope, New) == P::Success);
        CHECK(Rx->ConfirmCommands(Scope, Bytes, New) == C::Duplicate);
        return true;
    }
};

bool Reconciliation()
{
    TPair<2> W;
    CHECK(W.Start());
    auto& Client = W.Client;
    CHECK(Client.Submit(W.Replica, W.B.GetRegistry(), {1, 0}) == C::Stale);
    CHECK(W.Tick(W.B));
    CHECK(Client.Submit(W.Replica, W.B.GetRegistry(), {2, 0}) == C::Invalid && !W.Out().Pending());
    CHECK(Client.Submit(W.Replica, W.B.GetRegistry(), {1, 0}) == C::Success);
    CHECK(W.Replica.Submit(W.Replica.Resolve(7), "Ping", FGameplayValue::MakeMap()) == C::Success);
    CHECK(W.Submit({1, 0}) && W.Submit({0, -1}));
    CHECK(Client.LastInput() == 3 && W.Out().Pending() == 4 && W.Copy().Pose.Position[0] == 0);
    CHECK(Client.Predicted()->Position[0] == 2 && Client.Predicted()->Position[1] == -1);
    CHECK(W.Receive(3) && W.Receive(2) && !W.Decide() && W.Receive(0) && W.Receive(1));
    CHECK(!W.Decide()); // no completed authority simulation step
    CHECK(W.Tick(W.A) && W.Decide() && W.Decide() && !W.Decide());
    CHECK(W.Receipt(true) && Client.Pending() == 3 && !Client.Through());
    CHECK(W.Sync() && Client.Through() == 1 && Client.Pending() == 2);
    CHECK(W.Copy().Pose.Position[0] == 0.5 && Client.Predicted()->Position[0] == 1.5);
    CHECK(Client.Present(0)->Position[0] == 2 && Client.Present(0.05)->Position[0] == 1.75);
    CHECK(Client.Present(0.05)->Position[0] == 1.5);
    CHECK(W.Tick(W.A) && W.Decide() && W.Sync() && Client.Through() == 2 && Client.Pending() == 1);
    CHECK(W.Receipt(true) && Client.Pending() == 1); // correction arrived first
    CHECK(W.Tick(W.A) && W.Decide() && W.Receipt(false));
    CHECK(!Client.Pending() && Client.Predicted()->Position[1] == 0 && Client.LastInput() == 3);

    // External impulse consumes no input. The outstanding move must replay.
    CHECK(W.Submit({1, 0}) && W.Receive());
    auto Pose = W.Server().Pose;
    Pose.Position[0] = 4;
    CHECK(W.Protocol.Correct(W.Server(), 3, Pose) && W.Sync());
    CHECK(Client.Predicted()->Position[0] == 5 && W.Copy().Pose.Position[0] == 4);
    Client.Reset();
    CHECK(Client.Sync(W.Replica, W.B.GetRegistry(), W.Scope, 7) == P::Success);
    CHECK(W.Tick(W.A) && W.Decide() && W.Sync(P::Gap)); // lost history, hard rebase
    CHECK(Client.Through() == 4 && Client.Present(0)->Position[0] == 5 && W.Receipt(true));
    CHECK(W.Submit({1, 0}) && W.Receive());
    Pose.Position[0] = 90;
    CHECK(W.Protocol.Correct(W.Server(), 4, Pose, true) && W.Sync());
    CHECK(Client.Present(0)->Position[0] == 90 && !Client.Pending() && !Client.LastInput());
    CHECK(W.Decide() && W.Receipt(false) && W.Server().Pose.Position[0] == 90);
    CHECK(W.Submit({1, 0}) && W.Authority.Transfer(W.Player, 66) && W.Sync());
    CHECK(!Client.Predicted() && !Client.Pending() && Client.Sample(4));
    CHECK(W.Authority.Transfer(W.Player, W.Scope.Observer) && W.Sync() && !Client.LastInput());
    CHECK(W.Receive() && W.Decide() && W.Receipt(false));
    CHECK(W.Submit({1, 0}));
    CHECK(W.A.GetRegistry().DestroyEntity(W.Player));
    W.Player = W.A.GetRegistry().CreateEntity(FReplicationComponent{7, 2, W.Scope.Observer, 1}, TMovementState<2>{});
    CHECK(W.Sync() && !Client.Pending() && !Client.LastInput() && Client.Present(0)->Position[0] == 0);
    CHECK(W.A.GetRegistry().DestroyEntity(W.Player) && W.Sync(P::Gap));
    CHECK(!Client.Predicted() && !Client.Sample(0));
    return true;
}

bool GuardConfiguration()
{
    TMovementProtocol<2> Movement;
    FReplicationModel Authority{Role::Publisher}, Replica{Role::Subscriber, 21};
    for (auto* Model : {&Authority, &Replica})
    {
        CHECK(Model->Schema().AddDomain({1, "State", &Movement.Component(),
            {{"Through"}, {"Grant"}, {"PositionX"}}, EReplicationAudience::Owner}));
        CHECK(Model->Schema().AddDomain({2, "Others", &Movement.Component(),
            {{"Through"}, {"Grant"}}, EReplicationAudience::NonOwnerRelevant}));
    }
    CHECK(!Authority.ProtectWatermark(0, "Grant", "Through"));
    CHECK(!Authority.ProtectWatermark(2, "Grant", "Through"));
    CHECK(!Authority.ProtectWatermark(1, "Grant", "Grant"));
    CHECK(!Authority.ProtectWatermark(1, "Grant", "PositionX"));
    CHECK(!Authority.ProtectWatermark(1, "Grant", "Step")); // not in that domain
    CHECK(!Replica.ProtectWatermark(1, "Grant", "Through"));
    CHECK(Authority.ProtectWatermark(1, "Grant", "Through"));
    CHECK(!Authority.ProtectWatermark(1, "Grant", "Through"));
    return true;
}

bool Remote()
{
    TPair<3> W;
    CHECK(W.Start() && W.Submit({0, 0, 1}) && W.Receive() && W.Tick(W.A) && W.Decide());
    CHECK(W.Sync() && W.Receipt(true) && W.Client.Predicted()->Position[2] == 1);
    CHECK(W.Authority.Transfer(W.Player, 81) && W.Sync() && !W.Client.Predicted());
    CHECK(!W.Copy().Through && !W.Copy().Grant);
    CHECK(W.Authority.Transfer(W.Player, W.Scope.Observer) && W.Sync() && W.Client.Predicted());
    CHECK(!W.Copy().Through && !W.Copy().Grant && W.Server().Through == 1 && W.Server().Grant == 1);
    CHECK(W.Authority.Transfer(W.Player, 81) && W.Sync() && !W.Client.Predicted());
    auto Pose = W.Server().Pose;
    Pose.Position[2] = 3;
    CHECK(W.Tick(W.A) && W.Tick(W.A) && W.Protocol.Correct(W.Server(), 3, Pose) && W.Sync());
    CHECK(W.Client.Sample(2, 0.5)->Position[2] == 2.5 && W.Client.Sample(5)->Position[2] == 5);
    CHECK(!W.Client.Sample(5, 0.01) && !W.Client.Sample(0) && !W.Client.Sample(3, NAN));
    CHECK(W.A.Tick({.DeltaTime = 0.5}) == EGameplayTickResult::Success);
    CHECK(W.A.Tick({.DeltaTime = 0}) == EGameplayTickResult::Success); // pay down fixed-step debt
    const auto Step = W.A.GetClock().CompletedFixedSteps;
    CHECK(Step > 16 && W.Protocol.Correct(W.Server(), Step, Pose) && W.Sync());
    CHECK(!W.Client.Sample(4)); // bracket exceeds the allowed gap
    Pose.Position[2] = 200;
    CHECK(W.Protocol.Correct(W.Server(), Step, Pose, true) && W.Sync());
    CHECK(!W.Client.Sample(3) && W.Client.Sample(Step)->Position[2] == 200);
    return true;
}

bool LostInputs()
{
    TPair<2> W, Other;
    CHECK(W.Start() && Other.Start() && W.Submit({1, 0}) && W.Receive());
    auto& Client = W.Client;
    auto& Registry = W.B.GetRegistry();
    auto Wrong = W.Scope;
    ++Wrong.World;
    CHECK(Client.Sync(W.Replica, Registry, Wrong, 7) == P::Failed);
    Wrong = W.Scope;
    ++Wrong.Epoch;
    CHECK(Client.Sync(W.Replica, Registry, Wrong, 7) == P::Failed && Client.Pending() == 1);
    CHECK(Client.Sync(W.Replica, Other.B.GetRegistry(), W.Scope, 7) == P::Failed);
    CHECK(Client.Submit(W.Replica, Other.B.GetRegistry(), {1, 0}) == C::WrongScope);
    CHECK(Client.Submit(Other.Replica, Other.B.GetRegistry(), {1, 0}) == C::WrongScope);
    CHECK(W.Out().Pending() == 1 && !Other.Out().Pending());

    Client.Reset();
    CHECK(Client.Sync(W.Replica, Registry, W.Scope, 7) == P::Success);
    CHECK(Client.LastInput() == 1 && !Client.Pending() && !Client.Through());
    CHECK(Client.Submit(W.Replica, Registry, {1, 0}) == C::Stale);
    CHECK(W.Submit({1, 0}) && Client.LastInput() == 2 && W.Receive(1));
    CHECK(W.Tick(W.A) && W.Decide() && W.Sync(P::Gap));
    CHECK(Client.Through() == 1 && Client.Pending() == 1 && Client.Predicted()->Position[0] == 1.5);
    CHECK(W.Tick(W.A) && W.Decide() && W.Receipt(true) && W.Sync());
    CHECK(Client.Through() == 2 && !Client.Pending() && Client.Predicted()->Position[0] == 1.5);
    return true;
}

bool CatchUp()
{
    TPair<2> W;
    CHECK(W.Start() && W.B.Tick({.DeltaTime = 4.0 / 60}) == EGameplayTickResult::Success);
    CHECK(W.B.GetClock().CompletedFixedSteps == 4);
    for (FId I = 1; I <= 4; ++I)
        CHECK(W.Client.Submit(W.Replica, W.B.GetRegistry(), {1, 0}, I) == C::Success && W.Receive(I - 1));
    CHECK(W.A.Tick({.DeltaTime = 3.0 / 60}) == EGameplayTickResult::Success);
    CHECK(W.Decide() && W.Decide() && W.Decide() && !W.Decide() && W.Server().Step == 3);
    CHECK(W.Sync() && W.Client.Pending() == 1 && W.Client.Predicted()->Position[0] == 3.5);
    CHECK(W.Tick(W.A) && W.Decide() && W.Receipt(true) && W.Sync());
    CHECK(!W.Client.Pending() && W.Client.Predicted()->Position == W.Server().Pose.Position);
    return true;
}

bool Stress()
{
    TPair<2> W;
    CHECK(W.Start());
    const auto Begin = FClock::now();
    constexpr unsigned Rounds = 128, Batch = 8;
    for (unsigned Round = 0; Round < Rounds; ++Round)
    {
        for (unsigned I = 0; I < Batch; ++I) CHECK(W.Submit({1, 0}));
        for (unsigned I = Batch; I-- > 1;) CHECK(W.Receive(I));
        CHECK(!W.Decide() && W.Receive() && W.Tx->ReceiveCommand(W.Scope, W.Out().Packet()) == C::Duplicate);
        std::vector<std::byte> Delayed;
        for (unsigned I = 0; I < Batch; ++I)
        {
            CHECK(W.Tick(W.A) && W.Decide() && W.Build());
            if (!I)
            {
                auto Packet = W.Tx->State(W.Scope)->Packet();
                Delayed.assign(Packet.begin(), Packet.end());
            }
        }
        if (Round % 2) CHECK(W.Receipt(true) && W.Client.Pending() == Batch);
        CHECK(W.Apply() && W.Rx->Apply(W.B, W.Scope, Delayed) == R::Stale);
        if (!(Round % 2)) CHECK(W.Receipt(true));
        CHECK(W.Client.Through() == (Round + 1) * Batch && !W.Client.Pending());
        CHECK(W.Client.Predicted()->Position == W.Server().Pose.Position);
    }
    const auto End = FClock::now();
    std::printf("Prediction: %u fixed moves, %u delayed batches, %.3f ms\n",
        Rounds * Batch, Rounds, std::chrono::duration<double, std::milli>(End - Begin).count());
    return true;
}

struct FTest final : FEngineBase
{
    int OnRun() override
    {
        return Driver() && GuardConfiguration() && Reconciliation() && Remote() &&
            LostInputs() && CatchUp() && Stress() ? 0 : 1;
    }
};
} // namespace
MAHO_IMPLEMENT_ENGINE(FTest)
