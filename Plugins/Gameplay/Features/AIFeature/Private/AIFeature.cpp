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
    };

    TServiceLease<IAIService> Service;
    IAIWorld* World = nullptr;
    IECSRegistry* Registry = nullptr;
    std::unordered_map<FAssetGuid, FAIProgramHandle, FAssetGuidHasher> Programs;
    TComponentBindings<FAIAgentComponent, FBinding> Bindings;

    explicit FState(IECSRegistry& InRegistry) : Registry(&InRegistry), Bindings(InRegistry) {}

    ~FState()
    {
        // The service owns the world and every registration in it. Release the lease last.
        if (World && !Service->DestroyWorld(World)) { ReportError("AI feature world destruction failed"); }
    }

    bool Apply(const FAIAgentComponent& C, FBinding& B)
    {
        if (!B.Agent.IsValid() || B.Program != C.Program || B.InitialState != C.InitialState || B.Request != C.Request)
        {
            const auto Program = Programs.find(C.Program);
            if (Program == Programs.end()) { return false; }
            if (B.Agent.IsValid() && !World->DestroyAgent(B.Agent)) { return false; }
            B.Agent = World->CreateAgent(Program->second, C.Facts, C.InitialState);
            if (!B.Agent.IsValid()) { return false; }
            B.Program = C.Program;
            B.InitialState = C.InitialState;
            B.Request = C.Request;
        }
        else if (B.Facts != C.Facts && !World->SetFacts(B.Agent, C.Facts)) { return false; }
        B.Facts = C.Facts;
        return true;
    }

    bool Tick(const FSimulationClock& Clock)
    {
        bool Changed = false;
        if (!Bindings.Synchronize(Changed,
            [this](const FBinding& B) { return World->DestroyAgent(B.Agent); },
            [this](const FAIAgentComponent& C, FBinding& B) { return Apply(C, B); })) { return false; }
        // Direct users of GetWorld() must also advance when no ECS agents are active.
        World->Tick(Clock);
        const auto Stats = World->GetLastTickStats();
        if (Stats.InvalidClock) { return false; }
        if (Changed || Stats.Changed)
        {
            bool Ok = true;
            std::as_const(*Registry).Query().ForEach([&](FEntity Entity, const FAIAgentComponent& C)
            {
                const auto* B = Bindings.Find(Entity);
                FAIDecision Decision;
                if (!B || !World->GetDecision(B->Agent, Decision))
                {
                    Ok = false;
                    return;
                }
                if (C.Revision == Decision.Revision && C.State == Decision.State && C.Action == Decision.Action)
                {
                    return;
                }
                auto* Out = Registry->GetComponent<FAIAgentComponent>(Entity);
                if (!Out) { Ok = false; return; }
                Out->State = Decision.State;
                Out->Action = Decision.Action;
                Out->Revision = Decision.Revision;
            });
            if (!Ok) { return false; }
        }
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
    try
    {
        if (!State || !Context.Clock || Context.Registry != State->Registry
            || !Context.Synchronize<FAIAgentComponent>() || !State->Tick(*Context.Clock))
        {
            Context.Fail();
        }
    }
    catch (...) { Context.Fail(); }
}

} // namespace Maho
