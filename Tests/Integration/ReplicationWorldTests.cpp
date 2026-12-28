// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <ReplicationFeature/ReplicationFeature.h>

#include <array>
#include <cstdio>
#include <stdexcept>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using R = EReplicationResult;
constexpr FReplicationScope Public{73, 1, 21};
constexpr FReplicationScope Private{73, 1, 22};
constexpr FReplicationKey TestKey{89, 1, 5};
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "World %d: %s\n", __LINE__, #__VA_ARGS__); \
    return false; } } while(false)

struct FValue { unsigned PublicValue = 7; unsigned Secret = 58; };
struct FInstall
{
    FEntity Target;
    FValue Data;
    void operator()(IECSRegistry& World) const noexcept { *World.GetComponent<FValue>(Target) = Data; }
};

struct FFail final : IGameplayFeature
{
    std::string_view GetName() const noexcept override { return "Reject"; }
    void OnTick(const FGameplayTickContext& C) override { C.Fail(); }
};

template<ESpaceDimType D>
bool CheckWorld(FTaskSystem& Tasks, std::uint64_t Frame)
{
    FReplicationFeature Receiver(Public.World);
    TGameplayFramework<D> A, B;
    auto* Src = A.template AddFeature<FReplicationFeature>(Public.World, 2);
    auto* Dst = &Receiver;
    CHECK(Src && B.AttachExternalFeature(Dst) && A.Initialize() && B.Initialize());
    const auto Publish = EReplicationRole::Publisher;
    const auto Subscribe = EReplicationRole::Subscriber;
    CHECK(!Src->Open({{88, 1, 21}, Publish}));
    CHECK(Src->Open({Public, Publish}) && Src->Open({Private, Publish}));
    CHECK(!Src->Open({Public, Publish}) && !Src->Open({{73, 1, 23}, Publish}));
    CHECK(Dst->Open({Public, Subscribe}) && !Dst->Received(Public));
    CHECK(!Src->Commands(Public) && Dst->Commands(Public));
    const auto Owner = FReplicationComponent{TestKey.Object, TestKey.Generation, Public.Observer, 5};
    const auto E = A.GetRegistry().CreateEntity(Owner, FValue{});
    const auto T = B.GetRegistry().CreateEntity(Owner, FValue{0, 0});
    CHECK(E.IsValid() && T.IsValid());
    bool Visible = true;
    auto Project = [&](const IECSRegistry& World, FReplicationScope Peer)
    {
        std::vector<FReplicationRecord> Out;
        if (!Visible) return Out;
        const auto& V = *World.GetComponentConst<FValue>(E);
        Out.push_back({TestKey, {std::byte(V.PublicValue)}});
        if (Peer == Private) Out.push_back({{TestKey.Object, 1, 9}, {std::byte(V.Secret)}});
        return Out;
    };
    int Calls = 0;
    auto Prepare = [&](const IECSRegistry& World, FReplicationScope Peer,
        FReplicationView, FReplicationView Next) -> std::optional<FInstall>
    {
        ++Calls;
        if (Peer != Public || !World.GetComponentConst<FValue>(T) || Next.Records.size() > 1) return {};
        if (Next.Records.empty()) return FInstall{T, {0, 0}};
        const auto& Row = Next.Records[0];
        if (Row.Key != TestKey || Row.Payload.size() != 1) return {};
        return FInstall{T, {std::to_integer<unsigned>(Row.Payload[0]), 0}};
    };
    auto Value = [&]() { return *B.GetRegistry().template GetComponentConst<FValue>(T); };
    auto Wire = [&]() { return Src->State(Public)->Packet(); };
    auto Ack = [&]() { return Dst->State(Public)->Ack(); };

    CHECK(Src->Publish(B, Public, 200, Project) == R::Invalid);
    Tasks.Advance(Frame);
    FGameplayFrameParams Params;
    Params.Tasks = &Tasks;
    Params.bWaitTasksAtFrameEnd = false;
    CHECK(A.Tick(Params) == EGameplayTickResult::Pending);
    CHECK(Src->Publish(A, Public, 200, Project) == R::Invalid);
    CHECK(A.FinishTick() == EGameplayTickResult::Success);
    bool Guarded = false;
    CHECK(A.WithCompletedTick([&](IECSRegistry&, const FGameplayTickProgress&)
    {
        A.Shutdown();
        Guarded = A.IsInitialized() && A.Tick({}) == EGameplayTickResult::FeatureFailed &&
            Src->Publish(A, Public, 200, Project) == R::Invalid && !A.template AddFeature<FFail>();
    }) && Guarded);
    CHECK(Src->Publish(A, Public, 200, Project) == R::Success);
    CHECK(Src->Publish(A, Private, 200, Project) == R::Success);
    CHECK(Src->State(Public)->Staged().Records.size() == 1);
    CHECK(Src->State(Private)->Staged().Records.size() == 2);
    CHECK(Dst->Apply(B, Public, Src->State(Private)->Packet(), Prepare) == R::WrongScope);
    CHECK(Calls == 0 && Value().PublicValue == 0);
    const auto Reject = [](const auto&, auto, auto, auto) { return std::optional<FInstall>{}; };
    CHECK(Dst->Apply(B, Public, Wire(), Reject) == R::Invalid && Ack().empty());
    try
    {
        (void)Dst->Apply(B, Public, Wire(), [](const auto&, auto, auto, FReplicationView Candidate) -> std::optional<FInstall>
        {
            if (Candidate.Sequence) throw std::runtime_error("cancelled by domain");
            return {};
        });
        return false;
    }
    catch (const std::runtime_error&) {}
    CHECK(!Dst->State(Public)->Staged().Sequence && Ack().empty());
    CHECK(Dst->Apply(B, Public, Wire(), Prepare) == R::Success);
    CHECK(Dst->Apply(B, Public, Wire(), Prepare) == R::Duplicate);
    CHECK(Calls == 1 && Value().PublicValue == 7 && !Value().Secret);
    CHECK(!Src->State(Public)->Current().Sequence);
    CHECK(Src->Confirm(Public, Ack()) == R::Success && Src->State(Public)->Current().Step == 1);

    // Pending image returns to baseline before it is confirmed. The receiver
    // may already have installed that intermediate image.
    A.GetRegistry().template GetComponent<FValue>(E)->PublicValue = 9;
    CHECK(Src->Publish(A, Public, 200, Project) == R::Success);
    CHECK(Dst->Apply(B, Public, Wire(), Prepare) == R::Success && Value().PublicValue == 9);
    A.GetRegistry().template GetComponent<FValue>(E)->PublicValue = 7;
    CHECK(Src->Publish(A, Public, 200, Project) == R::Success);
    CHECK(Dst->Apply(B, Public, Wire(), Prepare) == R::Success && Value().PublicValue == 7);
    Visible = false;
    CHECK(Src->Publish(A, Public, 200, Project) == R::Success);
    CHECK(Dst->Apply(B, Public, Wire(), Prepare) == R::Success && Value().PublicValue == 0);
    CHECK(Src->Confirm(Public, Ack()) == R::Success);

    auto& Out = *Dst->Commands(Public);
    CHECK(Out.Submit(1, TestKey, 5, {}) == ECommandResult::Success);
    CHECK(Src->ReceiveCommand(Public, Out.Packet()) == ECommandResult::Success);
    CHECK(!Src->DecideNext(A, Public, [](auto&, auto, auto) noexcept -> std::optional<bool> { return {}; }));
    ++A.GetRegistry().template GetComponent<FReplicationComponent>(E)->AuthorityEpoch;
    CHECK(Src->DecideNext(A, Public, [E](IECSRegistry& W, FReplicationScope S, FCommandView V) noexcept
    { return W.GetComponentConst<FReplicationComponent>(E)->MayControl(S.Observer, V.Target, V.AuthorityEpoch); }));
    FCommandDecisions Decisions;
    CHECK(Out.Confirm(Src->Received(Public)->Receipt(), Decisions) == ECommandResult::Success);
    CHECK(!Decisions.Accepted(1) && Decisions.Last == 1);

    CHECK(Src->Close(Public) && !Src->State(Public));
    CHECK(Src->Open({{73, 2, 21}, Publish}) && Src->Confirm(Public, Ack()) == R::WrongScope);
    CHECK(A.template AddFeature<FFail>() && A.Tick({}) == EGameplayTickResult::FeatureFailed);
    CHECK(Src->Publish(A, Private, 200, Project) == R::Invalid);
    B.Shutdown();
    CHECK(!Dst->State(Public));
    return true;
}

class FTest final : public FEngineBase
{
    int OnRun() override
    {
        return CheckWorld<ESpaceDimType::Space2D>(TaskSystem(), 1) &&
            CheckWorld<ESpaceDimType::Space2_5D>(TaskSystem(), 2) &&
            CheckWorld<ESpaceDimType::Space3D>(TaskSystem(), 3) ? 0 : 1;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FTest)
