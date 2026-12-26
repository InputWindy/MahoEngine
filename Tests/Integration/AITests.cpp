// Copyright (c) 2026 Maho Engine contributors.
#include <AI/IAI.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <chrono>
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
    REQUIRE(Other->CreateAgent(OtherProgram).IsValid() && !Other->DestroyAgent(A));
    REQUIRE(!World->DestroyProgram(Program) && !Other->DestroyProgram(Program));
    FAIDecision D{};
    REQUIRE(World->GetDecision(A, D) && D.Action == 10 && D.Revision == 1);
    FSimulationClock Clock{};
    Clock.DeltaTime = -0.1;
    World->Tick(Clock);
    REQUIRE(World->GetLastTickStats().InvalidClock && World->GetLastTickStats().Pending == 3);
    Clock.DeltaTime = 0.0625;
    World->Tick(Clock);
    REQUIRE(World->GetLastTickStats().BudgetExhausted && World->GetLastTickStats().Evaluated == 1);
    REQUIRE(World->GetDecision(A, D) && D.Action == 20 && D.Revision == 2);
    REQUIRE(World->SetFacts(A, 0) && World->SetFacts(A, 3));
    REQUIRE(World->DestroyAgent(C));
    const auto Reused = World->CreateAgent(Program);
    REQUIRE(Reused.Index == C.Index && Reused != C && !World->SetFacts(C, 2));
    REQUIRE(!World->GetDecision(C, D) && !World->DestroyAgent(C));
    World->Tick(Clock);
    REQUIRE(World->GetDecision(B, D) && D.Action == 30);
    World->Tick(Clock);
    REQUIRE(World->GetDecision(A, D) && D.Action == 20);
    for (int I = 0; I < 8; ++I) { World->Tick(Clock); }
    REQUIRE(World->GetDecision(A, D) && D.Action == 30 && D.Revision == 3);
    REQUIRE(World->GetLastTickStats().Evaluated == 0);
    REQUIRE(World->SetFacts(B, 0) && World->DestroyAgent(B) && World->DestroyAgent(Reused));
    REQUIRE(World->DestroyAgent(A) && World->GetActiveAgentCount() == 0);
    REQUIRE(World->DestroyProgram(Program) && !World->CreateAgent(Program).IsValid());
    REQUIRE(Service.DestroyWorld(World) && Other->GetActiveAgentCount() == 1);
    REQUIRE(Service.DestroyWorld(Other) && !Service.GetWorldCount());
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
        World->Tick({});
        Samples[I] = std::chrono::duration<double, std::micro>(Timer::now() - Start).count();
        REQUIRE(World->GetLastTickStats().Changed == Agents.size());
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
        return Stress(*Service) ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FAITestApp)
