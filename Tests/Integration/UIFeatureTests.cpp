// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Inspect/IInspect.h>
#include <Runtime/EngineBase.h>
#include <UIFeature/UIFeature.h>

#include <chrono>
#include <cstdio>

#if __has_include(<UIRenderFeature/UIRenderFeature.h>) || __has_include(<RenderFramework/RenderFramework.h>) \
    || __has_include(<RHI/IRHI.h>) || __has_include(<imgui.h>)
#error UI logic must not pull in graphics or a particular backend
#endif

namespace
{
using namespace Maho;
#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "UIFeature %d: %s\n", __LINE__, #Expr); return false; } } while (false)

struct FFixed : TGameplayTraits<ESpaceDimType::Space2D>
{
    static constexpr bool bUseFixedStep = true;
};

bool Register(FUIFeature& Feature)
{
    std::string Local = "Game";
    Feature.SetOptions({.Width = 512, .Height = 256, .RenderScope = Local});
    Local.clear();
    FUIViewDesc View;
    View.Id = "Panel";
    View.RenderScope = "Game";
    View.ActivationKey = 7;
    auto& UI = Feature.Views();
    std::vector<FUINode> Nodes;
    FUIBuilder Builder(Nodes);
    Builder.Button("Ok", "OK");
    return UI.RegisterView(View) && UI.UpdateViewTree(View.Id, Builder.TakeNodes());
}

bool Run(FTaskSystem& Tasks)
{
    using Result = EGameplayTickResult;
    TGameplayFramework<TGameplayPolicyAdapter<ESpaceDimType::Space2D, FFixed>> A;
    TGameplayWorld<ESpaceDimType::Space3D> B;
    auto* First = A.AddFeature<FUIFeature>();
    auto* Second = B.AddFeature<FUIFeature>();
    CHECK(First && Second && !A.AddFeature<FUIFeature>());
    CHECK(A.Initialize({"First"}) && B.Initialize({"Second"}));
    CHECK(Register(*First) && Register(*Second));

    auto& Registry = A.GetRegistry();
    auto& Views = First->Views();
    const auto Owner = Registry.CreateEntityInPartition(1, FUIViewComponent{7, true});
    CHECK(Owner.IsValid() && !Views.GetDrawPacket());
    FGameplayFrameParams Step;
    Step.DeltaTime = 0.1;
    CHECK(A.Tick(Step) == Result::Success && B.Tick(Step) == Result::Success);
    auto Held = Views.GetDrawPacket();
    CHECK(Held && Held->Revision == 1 && A.GetClock().FixedStepCount > 1);
    CHECK(!Held->Commands.empty() && !Held->Atlases.empty());
    CHECK(Second->Views().GetDrawPacket() && Second->Views().GetDrawPacket()->Commands.empty());

    auto Inspect = GetInspectService();
    CHECK(Inspect);
    FInspectWorldBinding Binding;
    Binding.Name = "First";
    Binding.UI = &Views;
    CHECK(Inspect->RegisterWorld(Binding));
    const auto Response = Inspect->QueryPath("/app/ui?world=First&scope=Game");
    const auto Hidden = Inspect->QueryPath("/app/ui?world=First&scope=Editor");
    CHECK(Inspect->UnregisterWorld(Binding.Name));
    CHECK(Response.bOk && Response.PayloadJson.find("Panel") != std::string::npos);
    CHECK(Hidden.bOk && Hidden.PayloadJson.find("Panel") == std::string::npos);
    CHECK(Inspect->QueryPath("/app/ui?world=First").PayloadJson.find("false") != std::string::npos);

    Step.DeltaTime = 0;
    CHECK(A.Tick(Step) == Result::Success && Views.GetDrawPacket() == Held);
    Registry.SetPartitionGroupActive(1, false);
    CHECK(A.Tick({}) == Result::Success && Views.GetDrawPacket()->Commands.empty());
    Registry.SetPartitionGroupActive(1, true);
    CHECK(A.Tick({}) == Result::Success && !Views.GetDrawPacket()->Commands.empty());
    const auto Other = Registry.CreateEntity(FUIViewComponent{7, true});
    CHECK(Other.IsValid() && Registry.RemoveComponent<FUIViewComponent>(Owner));
    CHECK(A.Tick({}) == Result::Success && !Views.GetDrawPacket()->Commands.empty());
    CHECK(Registry.DestroyEntity(Other));
    CHECK(A.Tick({}) == Result::Success && Views.GetDrawPacket()->Commands.empty());

    constexpr std::size_t Count = 8192;
    for (std::size_t I = 0; I < Count; ++I)
    {
        CHECK(Registry.CreateEntityInPartition(2, FUIViewComponent{7, false}).IsValid());
    }
    Step.DeltaTime = 1.0 / 60;
    Step.Tasks = &Tasks;
    Step.FrameNumber = Tasks.Frame() + 1;
    Tasks.Advance(Step.FrameNumber);
    auto Write = Registry.Query().ScheduleParallel(Tasks, "UI.Show",
        [](FUIViewComponent& C) { C.bVisible = true; });
    CHECK(Write.IsValid() && A.Tick(Step) == Result::Success && !Views.GetDrawPacket()->Commands.empty());
    CHECK(First->GetLastVisitedOwners() == Count);
    const auto Version = Registry.GetWriteVersion();
    using Clock = std::chrono::steady_clock;
    const auto Begin = Clock::now();
    for (int I = 0; I < 128; ++I) CHECK(A.Tick({}) == Result::Success);
    const auto Active = Clock::now();
    CHECK(!First->GetLastVisitedOwners());
    CHECK(Registry.Query().WithChangedSinceVersion<FUIViewComponent>(Version).Count() == 0);
    Registry.SetPartitionGroupActive(2, false);
    for (int I = 0; I < 128; ++I) CHECK(A.Tick({}) == Result::Success);
    const auto End = Clock::now();
    CHECK(Views.GetDrawPacket()->Commands.empty());
    using Us = std::chrono::duration<double, std::micro>;
    std::printf("UIFeature owners=%zu active_us=%.3f idle_us=%.3f\n", Count,
        Us(Active - Begin).count() / 128, Us(End - Active).count() / 128);

    Registry.SetPartitionGroupActive(2, true);
    CHECK(A.Tick({}) == Result::Success);
    struct FUnrelated { int Count = 0; };
    for (int I = 0; I != 32; ++I)
    {
        const auto Temp = Registry.CreateEntity(FUnrelated{I});
        CHECK(Temp.IsValid() && Registry.DestroyEntity(Temp));
        CHECK(A.Tick({}) == Result::Success && !First->GetLastVisitedOwners());
    }
    const auto BeforeFailure = Views.GetDrawPacket();
    First->SetOptions({.Width = -1});
    CHECK(A.Tick({}) == Result::FeatureFailed && Views.GetDrawPacket() == BeforeFailure);
    A.Shutdown();
    CHECK(!Held->Commands.empty() && !Held->Atlases.front()->RGBA.empty());
    CHECK(B.Tick({}) == Result::Success && Second->Views().GetDrawPacket()->Revision == 2);
    struct FRejectAfterUI final : IGameplayFeature
    {
        std::string_view GetName() const noexcept override { return "AfterUI"; }
        void OnTick(const FGameplayTickContext& Context) override { Context.Fail(); }
    };
    CHECK(B.AddFeature<FRejectAfterUI>());
    CHECK(B.Tick({}) == Result::FeatureFailed && B.GetFailedFeatureName() == "AfterUI");
    const auto Published = Second->Views().GetDrawPacket();
    CHECK(Published && Published->Revision == 3);
    CHECK(B.Tick({}) == Result::FeatureFailed && Second->Views().GetDrawPacket() == Published);
    B.Shutdown();

    FUIFeature External;
    TGameplayWorld<ESpaceDimType::Space3D> World;
    CHECK(World.Initialize());
    for (int I = 0; I < 24; ++I)
    {
        CHECK(World.AttachExternalFeature(&External) && Register(External));
        CHECK(World.Tick({}) == Result::Success && External.Views().GetDrawPacket()->Revision == 1);
        CHECK(World.DetachExternalFeature(&External) && !External.Views().GetDrawPacket());
    }
    return true;
}

struct FTest final : FEngineBase
{
    int OnRun() override { return Run(TaskSystem()) ? 0 : 1; }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FTest)
