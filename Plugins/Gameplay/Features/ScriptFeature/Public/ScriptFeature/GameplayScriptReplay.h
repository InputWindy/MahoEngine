// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/GameplayReplay.h>
#include <ScriptFeature/GameplayScripts.h>

namespace Maho
{
/// Adapter for a self-contained script using the default service registry.
/// Each reconstruction owns a fresh VM and ECS. Every script feature must
/// explicitly opt into replay and avoid unrecorded inputs and external effects.
///
/// TRules supplies Source, Name, FSeed, FInput and an equality-comparable
/// FObservation. InitialInput(seed) and Input(command) return plain FScriptValue
/// snapshots (null rejects the input). OnAttach receives the seed via ctx.Input.
/// Observe(output, completedTick) must validate the initial and each subsequent
/// ctx:Output value, throwing on missing or stale observations. Persist only
/// logical project values, never ECS identities, VM state or handles.
///
/// Use FTape::Start, Record and Restore on the driver. For binary persistence,
/// include GameplayFramework/GameplayReplayArchive.h, register the project value
/// types and RegisterReplay<FTape>, then use Archive.Serialize and LoadGameplayReplay.
/// Bound input bytes and step count. Change the scenario when source or rules change.
template <typename TRules, ESpaceDimType Dim = ESpaceDimType::Space2D, typename TTraits = TGameplayTraits<Dim>>
struct TGameplayScriptReplayWorld
{
    using FTape = TGameplayReplay<typename TRules::FSeed, typename TRules::FInput, typename TRules::FObservation>;

    FGameplayScripts Scripts;
    TGameplayFramework<Dim, TTraits> Game;

    [[nodiscard]] bool Initialize(const typename TRules::FSeed& Seed)
    {
        auto& Services = GetServiceRegistry();
        const auto Initial = TRules::InitialInput(Seed);
        return !Initial.IsNull() && Scripts.Load(Services, TRules::Source, TRules::Name)
            && Scripts.SetInput(Initial) && Scripts.Install(Game) && Game.Initialize({}, Services);
    }

    [[nodiscard]] bool Apply(const typename TRules::FInput& Command)
    {
        const auto Next = TRules::Input(Command);
        return !Next.IsNull() && Scripts.SetInput(Next);
    }

    [[nodiscard]] typename TRules::FObservation Observe() const
    {
        return TRules::Observe(Scripts.Output(), Game.GetTickProgress().CompletedTick);
    }
};
} // namespace Maho
