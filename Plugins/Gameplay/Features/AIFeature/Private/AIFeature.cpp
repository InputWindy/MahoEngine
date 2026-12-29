// Copyright (c) 2026 Maho Engine contributors.
#include <AIFeature/AIFeature.h>
#include <Core/Diagnostics/Fatal.h>
#include <GameplayFramework/ComponentBindings.h>

#include <string>
#include <unordered_map>
#include <utility>

namespace Maho
{

struct FAIFeature::FState
{
    struct FBinding
    {
        FAIAgentHandle Agent{};
        FAssetGuid Program{};
        std::uint64_t Facts = 0;
        std::uint32_t InitialState = 0;
        std::uint32_t Request = 0;

        bool MatchesAgent(const FAIAgentComponent& C) const noexcept
        {
            return Agent.IsValid() && Program == C.Program && InitialState == C.InitialState && Request == C.Request;
        }
    };

    TServiceLease<IAIService> Service;
    IAIWorld* World = nullptr;
    IECSRegistry* Registry = nullptr;
    std::unordered_map<FAssetGuid, FAIProgramHandle, FAssetGuidHasher> Programs;
    TComponentBindings<FAIAgentComponent, FBinding> Bindings;
    TBindingOutputs<FAIAgentHandle> Outputs;
    FComponentSyncStats Stats{};
    bool Published = false;

    explicit FState(IECSRegistry& InRegistry) : Registry(&InRegistry), Bindings(InRegistry) {}

    ~FState()
    {
        // The service owns the world and every registration in it. Release the lease last.
        if (World && !Service->DestroyWorld(World)) { ReportError("AI feature world destruction failed"); }
    }

    bool Release(const FBinding& B)
    {
        return Outputs.Retire(B.Agent) && World->DestroyAgent(B.Agent);
    }

    bool Apply(FEntity Entity, const FAIAgentComponent& C, FBinding& B)
    {
        const auto Facts = C.EffectiveFacts();
        if (!B.MatchesAgent(C))
        {
            const auto Program = Programs.find(C.Program);
            if (Program == Programs.end()) { return false; }
            if (B.Agent.IsValid() && !Release(B)) { return false; }
            B.Agent = World->CreateAgent(Program->second, Facts, C.InitialState);
            if (!B.Agent.IsValid()) { return false; }
            B.Program = C.Program;
            B.InitialState = C.InitialState;
            B.Request = C.Request;
        }
        else if (B.Facts != Facts && !World->SetFacts(B.Agent, Facts)) { return false; }
        B.Facts = Facts;
        return Outputs.Include(Entity, B.Agent);
    }

    bool Publish(FEntity Entity, FAIAgentHandle Handle)
    {
        ++Stats.Readbacks;
        const auto* C = Registry->GetComponentConst<FAIAgentComponent>(Entity);
        FAIDecision Decision;
        if (!C || !World->GetDecision(Handle, Decision)) { return false; }
        if (C->Revision == Decision.Revision && C->State == Decision.State && C->Action == Decision.Action)
        {
            return true;
        }
        auto* Out = Registry->GetComponent<FAIAgentComponent>(Entity);
        if (!Out) { return false; }
        Out->State = Decision.State;
        Out->Action = Decision.Action;
        Out->Revision = Decision.Revision;
        ++Stats.WrittenRows;
        return true;
    }

    bool Tick(const FSimulationClock& Clock)
    {
        bool Changed = false;
        if (!Bindings.Synchronize(Changed,
            [this](const FBinding& B) { return Release(B); },
            [this](FEntity E, const FAIAgentComponent& C, FBinding& B) { return Apply(E, C, B); },
            &Stats)) { return false; }
        // Direct users of GetWorld() must also advance when no ECS agents are active.
        const auto Decisions = World->Tick(Clock);
        const auto TickStats = World->GetLastTickStats();
        Stats.Evaluated = TickStats.Evaluated;
        if (TickStats.InvalidClock || Decisions.size() != TickStats.Changed) { return false; }
        if (!Outputs.Publish(Decisions, [this](FEntity E, FAIAgentHandle H) { return Publish(E, H); })) { return false; }
        Bindings.Commit();
        return true;
    }
};

FAIFeature::FAIFeature(const FAIWorldDesc& Limits) : Settings(Limits)
{
    Settings.Name = {};
}
FAIFeature::~FAIFeature() = default;

bool FAIFeature::OnAttach(const FGameplayContext& Context)
{
    if (State || !Context.Services || !Context.Registry) { return false; }
    try
    {
        auto New = std::make_unique<FState>(*Context.Registry);
        New->Service = Context.Services->Acquire<IAIService>();
        if (!New->Service || !Context.Registry->RegisterComponent<FAIAgentComponent>()) { return false; }
        const std::string Name = std::string(Context.WorldName) + ".AI";
        auto Desc = Settings;
        Desc.Name = Name;
        Desc.Dimension = Context.Dimension;
        New->World = New->Service->CreateWorld(Desc);
        if (!New->World) { return false; }
        State = std::move(New);
        return true;
    }
    catch (...) { return false; }
}

void FAIFeature::OnDetach(const FGameplayContext& Context) noexcept
{
    if (State && Context.Registry == State->Registry) { State.reset(); }
}

IAIWorld* FAIFeature::GetWorld() const noexcept
{
    return State ? State->World : nullptr;
}

bool FAIFeature::GetDecision(FEntity Entity, FAIDecision& Out) const noexcept
{
    if (!State || !State->Published) { return false; }
    const auto* B = State->Bindings.Find(Entity);
    if (!B) { return false; }
    const auto& Registry = std::as_const(*State->Registry);
    const auto* C = Registry.GetComponentConst<FAIAgentComponent>(Entity);
    return C && B->MatchesAgent(*C) && B->Facts == C->EffectiveFacts()
        && Registry.IsPartitionGroupActive(Registry.GetEntityPartitionGroup(Entity))
        && State->World->GetDecision(B->Agent, Out);
}

bool FAIFeature::RegisterProgram(FAssetGuid Id, std::span<const FAIStateDesc> States) noexcept
{
    if (!State || !Id.IsValid()) { return false; }
    try
    {
        // Reserve the entry before the backend allocates anything.
        const auto [It, Added] = State->Programs.try_emplace(Id);
        if (!Added) { return false; }
        It->second = State->World->CreateProgram(States);
        if (It->second.IsValid()) { return true; }
        State->Programs.erase(It);
    }
    catch (...) { return false; }
    return false;
}

FComponentSyncStats FAIFeature::GetLastSyncStats() const noexcept
{
    return State && State->Published ? State->Stats : FComponentSyncStats{};
}

bool FAIFeature::UnregisterProgram(FAssetGuid Id) noexcept
{
    if (!State) { return false; }
    const auto It = State->Programs.find(Id);
    if (It == State->Programs.end() || !State->World->DestroyProgram(It->second)) { return false; }
    State->Programs.erase(It);
    return true;
}

void FAIFeature::OnTick(const FGameplayTickContext& Context)
{
    if (State) { State->Published = false; }
    try
    {
        if (!State || !Context.Clock || Context.Registry != State->Registry
            || !Context.Synchronize<FAIAgentComponent>() || !State->Tick(*Context.Clock))
        {
            Context.Fail();
            return;
        }
        State->Published = true;
    }
    catch (...) { Context.Fail(); }
}

} // namespace Maho
