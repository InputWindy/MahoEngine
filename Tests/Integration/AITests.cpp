// Copyright (c) 2026 Maho Engine contributors.
#include <AI/IAI.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

namespace
{
using namespace Maho;
#define REQUIRE(X) do { if (!(X)) { std::printf("AI failure at line %d: %s\n", __LINE__, #X); return false; } } while (false)

FAIProgramHandle MakeProgram(IAIWorld& World)
{
    const FAITransition Idle[]{{2, 3, 0}, {1, 1, 0}};
    const FAITransition Chase[]{{0, 0, 1}, {2, 3, 0, 0.25}};
    const FAITransition Attack[]{{0, 0, 2}};
    const FAIStateDesc States[]{{10, Idle}, {20, Chase}, {30, Attack}};
    return World.CreateProgram(States);
}

bool Exercise(IAIService& Service, ESpaceDimType Dim)
{
    std::string Name = "local";
    FAIWorldDesc Desc{Dim, 3, 0, Name, 1};
    auto* World = Service.CreateWorld(Desc);
    auto* Other = Service.CreateWorld(Desc);
    Name[0] = 'x';
    REQUIRE(World && Other && World->GetName() == "local" && World->GetDimension() == Dim);
    REQUIRE(Service.GetWorldCount() == 2);
    REQUIRE(!World->CreateProgram({}).IsValid());
    FAITransition Bad{1, 0, 0};
    const FAIStateDesc Invalid[]{{0, {&Bad, 1}}};
    REQUIRE(!World->CreateProgram(Invalid).IsValid());
    Bad = {0, 1, 1};
    REQUIRE(!World->CreateProgram(Invalid).IsValid());
    Bad = {0, 0, 0, std::numeric_limits<double>::quiet_NaN()};
    REQUIRE(!World->CreateProgram(Invalid).IsValid());

    const auto Program = MakeProgram(*World);
    const auto OtherProgram = MakeProgram(*Other);
    REQUIRE(Program.IsValid() && !Other->CreateAgent(Program).IsValid());
    REQUIRE(!World->CreateAgent(Program, 0, 3).IsValid());
    const auto A = World->CreateAgent(Program, 1);
    const auto B = World->CreateAgent(Program, 3);
    const auto C = World->CreateAgent(Program);
    REQUIRE(A.IsValid() && B.IsValid() && C.IsValid() && !World->CreateAgent(Program).IsValid());
    REQUIRE(A.Index != B.Index && A.Index != C.Index && B.Index != C.Index);
    REQUIRE(Other->CreateAgent(OtherProgram).IsValid() && !Other->DestroyAgent(A));
    REQUIRE(!World->DestroyProgram(Program) && !Other->DestroyProgram(Program));
    FAIDecision D{};
    REQUIRE(World->GetDecision(A, D) && D.Action == 10 && D.Revision == 1);
    REQUIRE(D.Agent == A && D.FactsRevision == 1 && D.ConsumedFactsRevision == 0 && !D.HasConsumedFacts());
    FSimulationClock Clock{};
    Clock.DeltaTime = -0.1;
    REQUIRE(World->Tick(Clock).empty());
    REQUIRE(World->GetLastTickStats().InvalidClock && World->GetLastTickStats().Pending == 3);
    REQUIRE(World->GetDecision(A, D) && !D.HasConsumedFacts());
    Clock.DeltaTime = 0.0625;
    const auto Changed = World->Tick(Clock);
    REQUIRE(Changed.size() == 1 && Changed.front() == A);
    REQUIRE(World->GetLastTickStats().BudgetExhausted && World->GetLastTickStats().Evaluated == 1);
    REQUIRE(World->GetDecision(A, D) && D.Action == 20 && D.Revision == 2);
    REQUIRE(D.HasConsumedFacts() && D.ConsumedFactsRevision == 1 && D.EvaluatedAt == Clock.DeltaTime);
    REQUIRE(World->SetFacts(A, 0) && World->SetFacts(A, 3));
    REQUIRE(World->SetFacts(A, 3) && World->GetDecision(A, D) && D.FactsRevision == 3);
    REQUIRE(!D.HasConsumedFacts() && D.ConsumedFactsRevision == 1);
    REQUIRE(World->DestroyAgent(C));
    const auto Reused = World->CreateAgent(Program);
    REQUIRE(Reused.Index == C.Index && Reused.Generation != C.Generation && !World->SetFacts(C, 2));
    REQUIRE(!World->GetDecision(C, D) && !World->DestroyAgent(C));
    REQUIRE(D.Agent == A && World->GetDecision(Reused, D) && D.Agent == Reused && !D.HasConsumedFacts());
    const auto Next = World->Tick(Clock);
    REQUIRE(Next.size() == 1 && Next.front() == B);
    REQUIRE(World->GetDecision(B, D) && D.Action == 30);
    REQUIRE(World->GetDecision(A, D) && !D.HasConsumedFacts() && D.EvaluatedAt == Clock.DeltaTime);
    REQUIRE(World->Tick(Clock).empty());
    REQUIRE(World->GetDecision(A, D) && D.Action == 20);
    // Still waiting for MinimumStateSeconds. Facts are consumed even though the timer requeues A.
    REQUIRE(D.HasConsumedFacts() && D.ConsumedFactsRevision == 3 && D.Revision == 2);
    REQUIRE(D.EvaluatedAt == 3 * Clock.DeltaTime && World->GetLastTickStats().Changed == 0);
    for (int I = 0; I < 8; ++I) { World->Tick(Clock); }
    REQUIRE(World->GetDecision(A, D) && D.Action == 30 && D.Revision == 3);
    REQUIRE(D.HasConsumedFacts() && D.FactsRevision == 3 && D.EvaluatedAt >= 0.3125);
    REQUIRE(World->GetLastTickStats().Evaluated == 0);
    REQUIRE(World->SetFacts(B, 0) && World->DestroyAgent(B) && World->DestroyAgent(Reused));
    REQUIRE(World->DestroyAgent(A) && World->GetActiveAgentCount() == 0);
    REQUIRE(World->DestroyProgram(Program) && !World->CreateAgent(Program).IsValid());
    REQUIRE(Service.DestroyWorld(World) && Other->GetActiveAgentCount() == 1);
    REQUIRE(Service.DestroyWorld(Other) && !Service.GetWorldCount());
    return true;
}

bool TimedAdmission(IAIService& Service)
{
    constexpr double Step = 1.0 / 60.0;
    const FAITransition Enter[]{{1, 1, 0, Step}}, Leave[]{{2, 1, 0, Step}};
    const FAIStateDesc States[]{{10, Enter}, {20, Leave}, {30, {}}};
    for (double Start : {1.0, 0x1p50})
    for (int Warmup : {0, 7})
    for (double Delta : {Step, std::nextafter(Step, 0.0), std::nextafter(Step, 1.0)})
    {
        auto* World = Service.CreateWorld({ESpaceDimType::Space3D, 2, 0, "Timers", 1});
        REQUIRE(World);
        FSimulationClock Clock{};
        Clock.DeltaTime = Start;
        REQUIRE(World->Tick(Clock).empty());
        // At 2^50 seconds the eighth step carries into the coarse clock.
        Clock.DeltaTime = Step;
        for (int I = 0; I < Warmup; ++I) { REQUIRE(World->Tick(Clock).empty()); }
        const auto Program = World->CreateProgram(States);
        const auto A = World->CreateAgent(Program, 1);
        const auto B = World->CreateAgent(Program, 1);
        REQUIRE(A.IsValid() && B.IsValid());
        // One decision per tick. The queued agent must see the same time
        // boundary even if the next admission advances the clock by zero.
        Clock.DeltaTime = Delta;
        const auto First = World->Tick(Clock);
        REQUIRE((Delta < Step) ? First.empty() : (First.size() == 1 && First[0] == A));
        Clock.DeltaTime = 0;
        const auto Second = World->Tick(Clock);
        REQUIRE((Delta < Step) ? Second.empty() : (Second.size() == 1 && Second[0] == B));
        FAIDecision D{};
        REQUIRE(World->GetDecision(B, D) && D.HasConsumedFacts() && D.Action == (Delta < Step ? 10u : 20u));
        // Start a second interval from the actual state-entry time. Use a
        // split step so the lost low bits cannot be recovered from Delta alone.
        Clock.DeltaTime = Step * 0.5;
        const auto Halfway = World->Tick(Clock);
        REQUIRE(Halfway.empty() == (Delta >= Step));
        Clock.DeltaTime = 0;
        World->Tick(Clock);
        Clock.DeltaTime = Step * 0.5;
        World->Tick(Clock);
        REQUIRE(World->GetDecision(A, D) && D.Action == (Delta < Step ? 20u : 30u));
        REQUIRE(Service.DestroyWorld(World));
    }
    return true;
}

bool Stress(IAIService& Service)
{
    FAIWorldDesc Desc{};
    Desc.MaxAgents = 8192;
    Desc.ThinkBudgetMs = 0;
    auto* World = Service.CreateWorld(Desc);
    REQUIRE(World);
    const auto Program = MakeProgram(*World);
    std::vector<FAIAgentHandle> Agents;
    for (unsigned I = 0; I < Desc.MaxAgents; ++I)
    {
        Agents.push_back(World->CreateAgent(Program));
        REQUIRE(Agents.back().IsValid());
    }
    using Timer = std::chrono::steady_clock;
    std::array<double, 128> Samples{};
    for (std::size_t I = 0; I < Samples.size(); ++I)
    {
        for (auto Agent : Agents) { REQUIRE(World->SetFacts(Agent, I % 2 ? 0 : 3)); }
        const auto Start = Timer::now();
        const auto Changed = World->Tick({});
        Samples[I] = std::chrono::duration<double, std::micro>(Timer::now() - Start).count();
        REQUIRE(World->GetLastTickStats().Changed == Agents.size() && std::ranges::equal(Changed, Agents));
        World->Tick({});
        World->Tick({});
        REQUIRE(!World->GetLastTickStats().Evaluated && !World->GetLastTickStats().Pending);
    }
    std::sort(Samples.begin(), Samples.end());
    std::printf("AI 8192 active 128 ticks us p50=%.2f p95=%.2f\n", Samples[64], Samples[121]);
    for (int I = 0; I < 32768; ++I)
    {
        auto& H = Agents[(I * 37) % Agents.size()];
        REQUIRE(World->SetFacts(H, 3) && World->DestroyAgent(H));
        H = World->CreateAgent(Program);
        REQUIRE(H.IsValid());
    }
    return Service.DestroyWorld(World);
}

class FAITestApp final : public FEngineBase
{
    int OnRun() override
    {
        auto Service = GetAIService();
        if (!Service) { return 1; }
        FAIWorldDesc Bad{};
        Bad.ThinkBudgetMs = std::numeric_limits<double>::infinity();
        if (Service->CreateWorld(Bad)) { return 1; }
        for (auto Dim : {ESpaceDimType::Space2D, ESpaceDimType::Space2_5D, ESpaceDimType::Space3D})
        {
            if (!Exercise(*Service, Dim)) { return 1; }
        }
        return TimedAdmission(*Service) && Stress(*Service) ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FAITestApp)
